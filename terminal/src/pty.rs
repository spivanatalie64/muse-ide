//! PTY shell management. std has no termios/pty/fork, so the handful of libc
//! calls this needs are declared directly -- no libc crate, no network at
//! build time. Constants are the Linux x86_64 values AcreetionOS targets.

use std::ffi::{CStr, CString};
use std::os::raw::{c_char, c_int, c_void};
use std::thread;
use std::time::{Duration, Instant};

const O_RDWR: c_int = 2;
const O_NOCTTY: c_int = 0o400;
const O_CLOEXEC: c_int = 0o2000000; // 0x80000
const TIOCSWINSZ: u64 = 0x5414;
const TIOCSCTTY: u64 = 0x540E;
const SIGHUP: c_int = 1;
const SIGKILL: c_int = 9;
const WNOHANG: c_int = 1;
const EINTR: c_int = 4;

#[repr(C)]
struct Winsize {
    ws_row: u16,
    ws_col: u16,
    ws_xpixel: u16,
    ws_ypixel: u16,
}

extern "C" {
    fn posix_openpt(flags: c_int) -> c_int;
    fn grantpt(fd: c_int) -> c_int;
    fn unlockpt(fd: c_int) -> c_int;
    fn ptsname_r(fd: c_int, buf: *mut c_char, buflen: usize) -> c_int;
    fn open(path: *const c_char, flags: c_int, ...) -> c_int;
    fn read(fd: c_int, buf: *mut c_void, count: usize) -> isize;
    fn write(fd: c_int, buf: *const c_void, count: usize) -> isize;
    fn dup2(oldfd: c_int, newfd: c_int) -> c_int;
    fn fork() -> c_int;
    fn setsid() -> c_int;
    fn ioctl(fd: c_int, request: u64, ...) -> c_int;
    fn kill(pid: c_int, sig: c_int) -> c_int;
    fn waitpid(pid: c_int, status: *mut c_int, options: c_int) -> c_int;
    fn execvp(file: *const c_char, argv: *const *const c_char) -> c_int;
    fn setenv(name: *const c_char, value: *const c_char, overwrite: c_int) -> c_int;
    fn chdir(path: *const c_char) -> c_int;
    fn close(fd: c_int) -> c_int;
    fn _exit(code: c_int) -> !;
}

fn errno_str() -> String {
    std::io::Error::last_os_error().to_string()
}

/// Raw read for the per-shell reader thread. Exposed so the thread can own the
/// fd lifetime: whichever thread reads a shell's master also closes it.
pub unsafe fn read_raw(fd: c_int, buf: *mut u8, len: usize) -> isize {
    read(fd, buf as *mut c_void, len)
}

pub unsafe fn close_raw(fd: c_int) {
    close(fd);
}

pub fn is_eintr(errno: i32) -> bool {
    errno == EINTR
}

pub struct PtyShell {
    pub pid: c_int,
    pub master: c_int,
    reaped: bool,
}

impl PtyShell {
    /// Opens a pty, forks, and execs `$SHELL -i` (or /bin/bash) in `cwd`.
    /// Child does only async-signal-safe calls between fork and exec.
    pub fn start(cwd: &str, rows: u16, cols: u16) -> Result<PtyShell, String> {
        let master = unsafe { posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC) };
        if master < 0 {
            return Err(format!("posix_openpt: {}", errno_str()));
        }
        if unsafe { grantpt(master) } != 0 || unsafe { unlockpt(master) } != 0 {
            let e = errno_str();
            unsafe { close(master) };
            return Err(format!("grantpt/unlockpt: {}", e));
        }
        let mut namebuf = [0 as c_char; 256];
        if unsafe { ptsname_r(master, namebuf.as_mut_ptr(), namebuf.len()) } != 0 {
            let e = errno_str();
            unsafe { close(master) };
            return Err(format!("ptsname_r: {}", e));
        }
        let ws = Winsize { ws_row: rows, ws_col: cols, ws_xpixel: 0, ws_ypixel: 0 };
        if unsafe { ioctl(master, TIOCSWINSZ, &ws as *const Winsize) } != 0 {
            /* Not fatal: the frontend sends a resize right after connecting. */
        }

        let slave_c = CString::new(unsafe { CStr::from_ptr(namebuf.as_ptr()) }.to_bytes()).map_err(|_| "bad pty name".to_string())?;
        let cwd_c = CString::new(cwd).map_err(|_| "bad cwd".to_string())?;
        let shell = std::env::var("SHELL").unwrap_or_else(|_| "/bin/bash".to_string());
        let shell_c = CString::new(shell).map_err(|_| "bad shell path".to_string())?;
        let arg_i = CString::new("-i").unwrap();
        let k_term = CString::new("TERM").unwrap();
        let v_term = CString::new("xterm-256color").unwrap();
        let k_color = CString::new("COLORTERM").unwrap();
        let v_color = CString::new("truecolor").unwrap();
        let k_ps1 = CString::new("PS1").unwrap();
        let v_ps1 = CString::new("\\[\\033[1;35m\\]muse\\[\\033[0m\\]:\\w\\$ ").unwrap();

        let pid = unsafe { fork() };
        if pid < 0 {
            let e = errno_str();
            unsafe { close(master) };
            return Err(format!("fork: {}", e));
        }
        if pid == 0 {
            /* child */
            unsafe {
                setsid();
                let sl = open(slave_c.as_ptr(), O_RDWR);
                if sl < 0 {
                    _exit(127);
                }
                ioctl(sl, TIOCSCTTY, 0);
                dup2(sl, 0);
                dup2(sl, 1);
                dup2(sl, 2);
                if sl > 2 {
                    close(sl);
                }
                close(master);
                setenv(k_term.as_ptr(), v_term.as_ptr(), 1);
                setenv(k_color.as_ptr(), v_color.as_ptr(), 1);
                setenv(k_ps1.as_ptr(), v_ps1.as_ptr(), 1);
                if chdir(cwd_c.as_ptr()) != 0 {
                    _exit(127);
                }
                let argv: [*const c_char; 3] = [shell_c.as_ptr(), arg_i.as_ptr(), std::ptr::null()];
                execvp(shell_c.as_ptr(), argv.as_ptr());
                _exit(127);
            }
        }
        /* parent */
        Ok(PtyShell { pid, master, reaped: false })
    }

    pub fn resize(&self, rows: u16, cols: u16) -> Result<(), String> {
        let ws = Winsize { ws_row: rows, ws_col: cols, ws_xpixel: 0, ws_ypixel: 0 };
        let r = unsafe { ioctl(self.master, TIOCSWINSZ, &ws as *const Winsize) };
        if r != 0 {
            Err(errno_str())
        } else {
            Ok(())
        }
    }

    /// Writes bytes to the shell's stdin. Errors are swallowed like the Python
    /// (os.write in a try/except): a dead shell is restarted by the caller.
    pub fn write_input(&self, data: &[u8]) {
        let mut off = 0;
        while off < data.len() {
            let n = unsafe { write(self.master, data[off..].as_ptr() as *const c_void, data.len() - off) };
            if n > 0 {
                off += n as usize;
            } else if n < 0 && std::io::Error::last_os_error().raw_os_error() == Some(EINTR) {
                continue;
            } else {
                break;
            }
        }
    }

    /// waitpid(WNOHANG); reaps the child when it has exited.
    pub fn alive(&mut self) -> bool {
        if self.reaped {
            return false;
        }
        let mut st: c_int = 0;
        let r = unsafe { waitpid(self.pid, &mut st, WNOHANG) };
        if r == 0 {
            true
        } else {
            self.reaped = true; // either reaped now or already gone (ECHILD)
            false
        }
    }

    /// SIGHUP the shell's process group, give it 2s, then SIGKILL. Does not
    /// close `master`: the reader thread owns that fd and closes it on EOF.
    pub fn stop(&mut self) {
        if self.reaped {
            return;
        }
        unsafe {
            kill(-self.pid, SIGHUP);
        }
        let deadline = Instant::now() + Duration::from_secs(2);
        let mut st: c_int = 0;
        loop {
            let r = unsafe { waitpid(self.pid, &mut st, WNOHANG) };
            if r != 0 {
                self.reaped = true;
                return;
            }
            if Instant::now() >= deadline {
                break;
            }
            thread::sleep(Duration::from_millis(25));
        }
        unsafe {
            kill(-self.pid, SIGKILL);
            kill(self.pid, SIGKILL);
            waitpid(self.pid, &mut st, 0);
        }
        self.reaped = true;
    }
}

impl Drop for PtyShell {
    fn drop(&mut self) {
        self.stop();
    }
}
