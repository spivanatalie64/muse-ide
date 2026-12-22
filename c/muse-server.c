/* muse-server -- the Muse IDE HTTP API server, in C.
 *
 * Drop-in replacement for the old /opt/muse-ide/ide/server.py:
 *   - same bind (127.0.0.1:4747), same routes, same JSON shapes
 *   - serves the IDE page and vendor assets out of the static dir
 *   - file explorer / editor API confined to ~/muse-code
 *   - grep / git / shell helpers
 *   - proxies chat to `opencode serve` on 127.0.0.1:4096 and starts it on demand
 *
 * No Python, no libraries beyond libc + pthreads. One thread per connection,
 * same as the Python ThreadingHTTPServer it replaces -- chat can sit up to
 * 150s waiting on opencode, so serializing connections would freeze the page.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "json.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VERSION "1.3.0"
#define OC_HOST "127.0.0.1"
#define OC_PORT 4096
#define MAX_REQUEST (64u * 1024u * 1024u)

/* ---- paths ------------------------------------------------------------- */

static char g_root[PATH_MAX];       /* ~/muse-code, as the page and messages show it */
static char g_root_real[PATH_MAX];  /* same path resolved -- the confinement boundary */
static char g_static[PATH_MAX];
static char g_ocdir[PATH_MAX];
static char g_oclog[PATH_MAX];
static char g_tokenfile[PATH_MAX];
static char g_muselog[PATH_MAX];
static int g_port = 4747;

static void path_join(char *out, size_t sz, const char *a, const char *b) {
    if (a[0] && a[strlen(a) - 1] == '/') snprintf(out, sz, "%s%s", a, b);
    else snprintf(out, sz, "%s/%s", a, b);
}

/* ---- small utilities --------------------------------------------------- */

static double mono_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

static char *xstrdup(const char *s) {
    char *p = strdup(s ? s : "");
    if (!p) {
        fprintf(stderr, "muse-server: out of memory\n");
        abort();
    }
    return p;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Python str.strip() on an ASCII whitespace set. */
static char *strip_dup(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '\f' || *s == '\v') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' ||
                     s[n - 1] == '\r' || s[n - 1] == '\f' || s[n - 1] == '\v')) n--;
    char *out = malloc(n + 1);
    if (!out) abort();
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

/* Truncate to at most n bytes without splitting a UTF-8 sequence. Python
 * slices by character; a broken escape in a JSON reply is worse than the
 * off-by-a-few-bytes truncation length. */
static size_t utf8_prefix(const char *s, size_t len, size_t n) {
    if (len <= n) return len;
    size_t cut = n;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    return cut;
}

/* ---- path confinement -------------------------------------------------- */

/* Lexically normalize an absolute path: collapse //, /./ and /../ */
static void normalize_path(const char *in, char *out, size_t outsz) {
    const char *comps[512];
    size_t lens[512];
    int n = 0;
    const char *p = in;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (n > 0) n--;
            continue;
        }
        if (n < 512) {
            comps[n] = start;
            lens[n] = len;
            n++;
        }
    }
    size_t j = 0;
    if (n == 0) {
        if (outsz >= 2) { out[0] = '/'; out[1] = '\0'; }
        return;
    }
    for (int i = 0; i < n && j + 1 < outsz; i++) {
        out[j++] = '/';
        size_t len = lens[i];
        if (j + len >= outsz) len = outsz - j - 1;
        memcpy(out + j, comps[i], len);
        j += len;
    }
    out[j] = '\0';
}

static int path_below_root(const char *full) {
    size_t rl = strlen(g_root_real);
    return !strncmp(full, g_root_real, rl) && (full[rl] == '\0' || full[rl] == '/');
}

/* Resolve p the way os.path.realpath does: symlinks in the parts that exist,
 * lexical normalisation for the part that does not exist yet. Returns a
 * malloc'd absolute path -- it may be outside the root; the caller checks. */
static char *resolve_any(const char *p) {
    char tmp[PATH_MAX * 2];
    snprintf(tmp, sizeof tmp, "%s", p);
    char tail[PATH_MAX * 2] = "";
    char resolved[PATH_MAX * 2];
    for (;;) {
        if (realpath(tmp, resolved)) break;
        char *slash = strrchr(tmp, '/');
        if (!slash) return NULL;
        char comp[PATH_MAX];
        snprintf(comp, sizeof comp, "%s", slash + 1);
        if (comp[0]) {
            /* tail always starts with '/', so joining is just concatenation */
            char nt[PATH_MAX * 2];
            snprintf(nt, sizeof nt, "/%s%s", comp, tail);
            snprintf(tail, sizeof tail, "%s", nt);
        }
        if (slash == tmp) {
            tmp[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
    char combined[PATH_MAX * 4];
    snprintf(combined, sizeof combined, "%s%s", resolved, tail);
    char *out = malloc(PATH_MAX * 2);
    if (!out) abort();
    normalize_path(combined, out, PATH_MAX * 2);
    return out;
}

static char *confined(const char *p) {
    if (!p) p = "";
    char cand[PATH_MAX * 2];
    if (p[0] == '/') {
        snprintf(cand, sizeof cand, "%s", p);
    } else {
        const char *q = p;
        while (*q == '/') q++;
        snprintf(cand, sizeof cand, "%s/%s", g_root_real, q);
    }
    char *full = resolve_any(cand);
    if (!full) return NULL;
    if (!path_below_root(full)) {
        free(full);
        return NULL;
    }
    return full;
}

/* Path relative to the root for JSON responses (os.path.relpath). */
static char *rel_to_root(const char *full) {
    if (!strcmp(full, g_root_real)) return xstrdup(".");
    size_t rl = strlen(g_root_real);
    if (!strncmp(full, g_root_real, rl) && full[rl] == '/') return xstrdup(full + rl + 1);
    return xstrdup(full);
}

/* ---- URL / query helpers ---------------------------------------------- */

static char *url_decode(const char *s, size_t n) {
    char *out = malloc(n + 1);
    if (!out) abort();
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '+') {
            out[j++] = ' ';
        } else if (c == '%' && i + 2 < n && hexval(s[i + 1]) >= 0 && hexval(s[i + 2]) >= 0) {
            out[j++] = (char)(hexval(s[i + 1]) * 16 + hexval(s[i + 2]));
            i += 2;
        } else {
            out[j++] = c;
        }
    }
    out[j] = '\0';
    return out;
}

static char *query_param(const char *query, const char *name) {
    if (!query) return NULL;
    size_t nlen = strlen(name);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t pairlen = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', pairlen);
        size_t klen = eq ? (size_t)(eq - p) : pairlen;
        if (klen == nlen && !strncmp(p, name, klen)) {
            const char *v = eq ? eq + 1 : "";
            size_t vlen = eq ? pairlen - klen - 1 : 0;
            return url_decode(v, vlen);
        }
        if (!amp) break;
        p = amp + 1;
    }
    return NULL;
}

/* ---- HTTP I/O ---------------------------------------------------------- */

static void write_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (n == 0) return;
        p += n;
        len -= (size_t)n;
    }
}

static const char *http_reason(int code) {
    switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    default: return "Error";
    }
}

static void send_http(int fd, int code, const char *ctype, const void *body, size_t len) {
    char hdr[512];
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n",
                     code, http_reason(code), ctype, len);
    if (n > 0) write_all(fd, hdr, (size_t)n);
    if (len) write_all(fd, body, len);
}

static void send_json_buf(int fd, int code, const sbuf *b) {
    send_http(fd, code, "application/json", b->data ? b->data : "", b->len);
}

static void send_json_err(int fd, int code, const char *msg) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"error\":");
    sb_json_cstr(&b, msg);
    sb_putc(&b, '}');
    send_json_buf(fd, code, &b);
    sb_free(&b);
}

/* ---- process runner ---------------------------------------------------- */

typedef struct {
    char *out;
    size_t outlen;
} capbuf;

static void capbuf_append(capbuf *c, const char *data, size_t n, size_t cap, int tail_mode) {
    if (cap == 0) cap = SIZE_MAX;
    if (tail_mode) {
        /* Keep the newest bytes: /api/run reports the tail of the output. */
        if (n >= cap) {
            memcpy(c->out ? c->out : (c->out = malloc(cap)), data + n - cap, cap);
            c->outlen = cap;
            return;
        }
        if (c->outlen + n > cap) {
            size_t drop = c->outlen + n - cap;
            memmove(c->out, c->out + drop, c->outlen - drop);
            c->outlen -= drop;
        }
        char *p = realloc(c->out, c->outlen + n + 1);
        if (!p) abort();
        c->out = p;
        memcpy(c->out + c->outlen, data, n);
        c->outlen += n;
        c->out[c->outlen] = '\0';
    } else {
        /* Keep the first cap bytes and discard the rest (search wants the head). */
        if (c->outlen >= cap) return;
        size_t take = cap - c->outlen;
        if (take > n) take = n;
        char *p = realloc(c->out, c->outlen + take + 1);
        if (!p) abort();
        c->out = p;
        memcpy(c->out + c->outlen, data, take);
        c->outlen += take;
        c->out[c->outlen] = '\0';
    }
}

typedef struct {
    int rc;          /* exit code, or -signal if killed by a signal */
    int timed_out;
    int spawn_err;   /* errno from fork/pipe, 0 if the child ran */
    char *out;
    size_t outlen;
} proc_result;

static void proc_result_free(proc_result *r) {
    free(r->out);
    memset(r, 0, sizeof *r);
}

/* Runs argv in cwd. two_pipes=1 captures stderr in its own pipe and appends it
 * after stdout, matching Python's (p.stdout + p.stderr) for /api/run;
 * two_pipes=0 discards stderr. timeout_s kills the whole process group so a
 * timed-out shell pipeline does not leave children behind. */
static int run_proc(char *const argv[], const char *cwd, int timeout_s, int two_pipes,
                    size_t cap, int tail_mode, proc_result *res) {
    memset(res, 0, sizeof *res);
    int outp[2] = {-1, -1};
    int errp[2] = {-1, -1};
    if (pipe2(outp, O_CLOEXEC) != 0) {
        res->spawn_err = errno;
        return -1;
    }
    if (two_pipes && pipe2(errp, O_CLOEXEC) != 0) {
        res->spawn_err = errno;
        close(outp[0]);
        close(outp[1]);
        return -1;
    }
    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        res->spawn_err = errno;
        close(outp[0]);
        close(outp[1]);
        if (two_pipes) { close(errp[0]); close(errp[1]); }
        if (devnull >= 0) close(devnull);
        return -1;
    }
    if (pid == 0) {
        /* Only async-signal-safe calls from here to exec. */
        setpgid(0, 0);
        if (cwd && chdir(cwd) != 0) _exit(127);
        dup2(outp[1], 1);
        dup2(two_pipes ? errp[1] : (devnull >= 0 ? devnull : 2), 2);
        if (devnull >= 0) close(devnull);
        close(outp[0]);
        close(outp[1]);
        if (two_pipes) {
            close(errp[0]);
            close(errp[1]);
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    close(outp[1]);
    if (two_pipes) close(errp[1]);
    if (devnull >= 0) close(devnull);

    int ro = outp[0];
    int re = two_pipes ? errp[0] : -1;
    fcntl(ro, F_SETFL, fcntl(ro, F_GETFL) | O_NONBLOCK);
    if (re >= 0) fcntl(re, F_SETFL, fcntl(re, F_GETFL) | O_NONBLOCK);

    capbuf out = {0}, err = {0};
    double deadline = mono_now() + (double)timeout_s;
    int status = 0, exited = 0, timed_out = 0;
    char buf[65536];

    while (!exited) {
        struct pollfd fds[2];
        nfds_t nf = 0;
        if (ro >= 0) { fds[nf].fd = ro; fds[nf].events = POLLIN; fds[nf].revents = 0; nf++; }
        if (re >= 0) { fds[nf].fd = re; fds[nf].events = POLLIN; fds[nf].revents = 0; nf++; }
        double remain = deadline - mono_now();
        if (remain <= 0) { timed_out = 1; break; }
        int ms = (int)(remain * 1000.0);
        if (ms > 30) ms = 30; /* wake often enough to notice the child exiting */
        if (nf) poll(fds, nf, ms);
        else sleep_ms(20);

        if (ro >= 0) {
            ssize_t n = read(ro, buf, sizeof buf);
            if (n > 0) capbuf_append(&out, buf, (size_t)n, cap, tail_mode);
            else if (n == 0 || (errno != EAGAIN && errno != EINTR)) { close(ro); ro = -1; }
        }
        if (re >= 0) {
            ssize_t n = read(re, buf, sizeof buf);
            if (n > 0) capbuf_append(&err, buf, (size_t)n, cap, tail_mode);
            else if (n == 0 || (errno != EAGAIN && errno != EINTR)) { close(re); re = -1; }
        }
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            exited = 1;
            /* The child is gone; whatever it wrote is sitting in the pipes. */
            while (ro >= 0) {
                ssize_t n = read(ro, buf, sizeof buf);
                if (n > 0) capbuf_append(&out, buf, (size_t)n, cap, tail_mode);
                else break;
            }
            while (re >= 0) {
                ssize_t n = read(re, buf, sizeof buf);
                if (n > 0) capbuf_append(&err, buf, (size_t)n, cap, tail_mode);
                else break;
            }
            if (ro >= 0) close(ro);
            if (re >= 0) close(re);
            ro = re = -1;
        }
    }
    if (timed_out) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        if (ro >= 0) close(ro);
        if (re >= 0) close(re);
    }

    if (WIFEXITED(status)) res->rc = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) res->rc = -WTERMSIG(status);
    else res->rc = -1;
    res->timed_out = timed_out;

    if (two_pipes && err.outlen) capbuf_append(&out, err.out ? err.out : "", err.outlen, cap, tail_mode);
    free(err.out);
    res->out = out.out;
    res->outlen = out.outlen;
    return 0;
}

/* ---- base64 (token + opencode basic auth) ------------------------------ */

static char *b64encode(const unsigned char *in, size_t n, int url_safe, int pad) {
    static const char tstd[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static const char turl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char *tab = url_safe ? turl : tstd;
    size_t outn = (n + 2) / 3 * 4;
    char *out = malloc(outn + 1);
    if (!out) abort();
    size_t j = 0;
    size_t i = 0;
    while (i + 2 < n) {
        unsigned v = ((unsigned)in[i] << 16) | ((unsigned)in[i + 1] << 8) | in[i + 2];
        out[j++] = tab[(v >> 18) & 63];
        out[j++] = tab[(v >> 12) & 63];
        out[j++] = tab[(v >> 6) & 63];
        out[j++] = tab[v & 63];
        i += 3;
    }
    if (i + 1 == n) {
        unsigned v = (unsigned)in[i] << 16;
        out[j++] = tab[(v >> 18) & 63];
        out[j++] = tab[(v >> 12) & 63];
        if (pad) { out[j++] = '='; out[j++] = '='; }
    } else if (i + 2 == n) {
        unsigned v = ((unsigned)in[i] << 16) | ((unsigned)in[i + 1] << 8);
        out[j++] = tab[(v >> 18) & 63];
        out[j++] = tab[(v >> 12) & 63];
        out[j++] = tab[(v >> 6) & 63];
        if (pad) out[j++] = '=';
    }
    out[j] = '\0';
    return out;
}

/* ---- opencode token ---------------------------------------------------- */

static pthread_mutex_t g_tok_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_tok[128];
static int g_tok_loaded;

/* Same contract as the Python: ~/muse-code/.opencode-serve-token, created 0600
 * on first use. Both the IDE server and opencode itself read this file; if the
 * file cannot be created the generated token is still returned so the failure
 * surfaces as an opencode 401 instead of a crash. */
static void oc_token(char out[128]) {
    pthread_mutex_lock(&g_tok_lock);
    if (!g_tok_loaded) {
        char t[128] = "";
        int fd = open(g_tokenfile, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t n = read(fd, t, sizeof t - 1);
            close(fd);
            if (n > 0) {
                t[n] = '\0';
                while (n > 0 && isspace((unsigned char)t[n - 1])) t[--n] = '\0';
                char *s = t;
                while (*s && isspace((unsigned char)*s)) s++;
                if (*s) memmove(t, s, strlen(s) + 1);
            }
        }
        if (!t[0]) {
            unsigned char rnd[32];
            int rfd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (rfd >= 0) {
                if (read(rfd, rnd, sizeof rnd) != (ssize_t)sizeof rnd) memset(rnd, 0, sizeof rnd);
                close(rfd);
            } else {
                memset(rnd, 0, sizeof rnd);
            }
            char *b = b64encode(rnd, sizeof rnd, 1, 0);
            snprintf(t, sizeof t, "%s", b);
            free(b);
            int wfd = open(g_tokenfile, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (wfd >= 0) {
                write_all(wfd, t, strlen(t));
                close(wfd);
            }
        }
        snprintf(g_tok, sizeof g_tok, "%s", t);
        g_tok_loaded = 1;
    }
    snprintf(out, 128, "%s", g_tok);
    pthread_mutex_unlock(&g_tok_lock);
}

/* ---- opencode HTTP client ---------------------------------------------- */

typedef struct {
    int transport_err;
    int status;
    char *body;
    size_t len;
} hresp;

static void hresp_free(hresp *r) {
    free(r->body);
    memset(r, 0, sizeof *r);
}

/* Decodes a chunked body. Re-run from scratch as bytes arrive; returns -1 on
 * malformed input, 0 otherwise, with *complete set once the 0-length chunk
 * (and its empty trailer line) has been seen. */
static int chunked_decode(const char *b, size_t n, sbuf *out, int *complete) {
    *complete = 0;
    size_t i = 0;
    for (;;) {
        size_t ls = i;
        while (i < n && b[i] != '\n') i++;
        if (i >= n) return 0;
        size_t le = i;
        if (le > ls && b[le - 1] == '\r') le--;
        size_t sz = 0;
        int any = 0;
        for (size_t k = ls; k < le; k++) {
            int h = hexval(b[k]);
            if (h < 0) {
                if (b[k] == ' ' || b[k] == ';') break;
                return -1;
            }
            sz = sz * 16 + (size_t)h;
            any = 1;
            if (sz > (1u << 28)) return -1;
        }
        if (!any) return -1;
        i++;
        if (sz == 0) {
            /* Trailers: an empty line ends the body. */
            for (;;) {
                size_t ts = i;
                while (i < n && b[i] != '\n') i++;
                if (i >= n) return 0;
                size_t te = i;
                if (te > ts && b[te - 1] == '\r') te--;
                i++;
                if (te == ts) {
                    *complete = 1;
                    return 0;
                }
            }
        }
        if (n - i < sz + 2) return 0;
        sb_putn(out, b + i, sz);
        i += sz;
        if (b[i] == '\r' && i + 1 < n && b[i + 1] == '\n') i += 2;
        else if (b[i] == '\n') i++;
        else return -1;
    }
}

/* One HTTP/1.1 exchange with opencode on loopback. Connection: close; reads
 * until the body is complete (Content-Length, chunked, or EOF), timeout_s
 * overall. Transport failures set transport_err instead of returning a status
 * so chat_send can tell "opencode down" from "opencode said no". */
static void oc_call(const char *method, const char *path, const char *body, size_t bodylen,
                    int timeout_s, hresp *r) {
    memset(r, 0, sizeof *r);
    char tok[128];
    oc_token(tok);
    char cred[256];
    snprintf(cred, sizeof cred, "opencode:%s", tok);
    char *auth = b64encode((unsigned char *)cred, strlen(cred), 0, 1);

    sbuf req;
    sb_init(&req);
    sb_printf(&req, "%s %s HTTP/1.1\r\nHost: %s:%d\r\nAuthorization: Basic %s\r\n"
                    "Content-Type: application/json\r\nAccept: */*\r\n",
              method, path, OC_HOST, OC_PORT, auth);
    if (body || !strcasecmp(method, "POST")) sb_printf(&req, "Content-Length: %zu\r\n", bodylen);
    sb_puts(&req, "Connection: close\r\n\r\n");
    if (body && bodylen) sb_putn(&req, body, bodylen);
    free(auth);

    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) {
        sb_free(&req);
        r->transport_err = 1;
        return;
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(OC_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    double deadline = mono_now() + (double)timeout_s;
    int flags = fcntl(s, F_GETFL);
    fcntl(s, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(s, (struct sockaddr *)&sa, sizeof sa);
    if (rc != 0 && errno != EINPROGRESS) {
        close(s);
        sb_free(&req);
        r->transport_err = 1;
        return;
    }
    if (rc != 0) {
        struct pollfd pf = {s, POLLOUT, 0};
        int pr = poll(&pf, 1, timeout_s * 1000);
        if (pr <= 0) {
            close(s);
            sb_free(&req);
            r->transport_err = 1;
            return;
        }
        int soerr = 0;
        socklen_t sl = sizeof soerr;
        getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        if (soerr) {
            close(s);
            sb_free(&req);
            r->transport_err = 1;
            return;
        }
    }

    size_t off = 0;
    int failed = 0;
    while (off < req.len) {
        ssize_t n = send(s, req.data + off, req.len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            double remain = deadline - mono_now();
            if (remain <= 0) { failed = 1; break; }
            struct pollfd pf = {s, POLLOUT, 0};
            if (poll(&pf, 1, (int)(remain * 1000)) <= 0) { failed = 1; break; }
            continue;
        }
        failed = 1;
        break;
    }
    sb_free(&req);
    if (failed) {
        close(s);
        r->transport_err = 1;
        return;
    }

    sbuf raw;
    sb_init(&raw);
    int complete = 0;
    while (!complete) {
        double remain = deadline - mono_now();
        if (remain <= 0) { failed = 1; break; }
        struct pollfd pf = {s, POLLIN, 0};
        int pr = poll(&pf, 1, (int)(remain * 1000));
        if (pr < 0) {
            if (errno == EINTR) continue;
            failed = 1;
            break;
        }
        if (pr == 0) { failed = 1; break; }
        char buf[65536];
        ssize_t n = recv(s, buf, sizeof buf, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            failed = 1;
            break;
        }
        if (n == 0) {
            complete = 1; /* server closed: body is whatever we have */
            break;
        }
        sb_putn(&raw, buf, (size_t)n);
        if (raw.len > MAX_REQUEST) { failed = 1; break; }

        /* Check whether the body is fully here yet. */
        if (raw.data) {
            char *sep = memmem(raw.data, raw.len, "\r\n\r\n", 4);
            if (sep) {
                size_t hlen = (size_t)(sep - raw.data) + 4;
                size_t blen = raw.len - hlen;
                int chunked = 0;
                long long clen = -1;
                const char *p = raw.data;
                const char *hend = sep;
                /* skip status line */
                const char *nl = memchr(p, '\n', (size_t)(hend - p));
                if (nl) p = nl + 1;
                while (p < hend) {
                    const char *le = memchr(p, '\n', (size_t)(hend - p));
                    if (!le) break;
                    size_t ll = (size_t)(le - p);
                    if (ll && p[ll - 1] == '\r') ll--;
                    if (ll > 18 && !strncasecmp(p, "transfer-encoding:", 18)) {
                        if (memmem(p + 18, ll - 18, "chunked", 7)) chunked = 1;
                    } else if (ll > 15 && !strncasecmp(p, "content-length:", 15)) {
                        const char *v = p + 15;
                        while (v < p + ll && (*v == ' ' || *v == '\t')) v++;
                        long long cv = 0;
                        int ok = 0;
                        while (v < p + ll && *v >= '0' && *v <= '9') { cv = cv * 10 + (*v - '0'); ok = 1; v++; }
                        if (ok) clen = cv;
                    }
                    p = le + 1;
                }
                if (chunked) {
                    sbuf dec;
                    sb_init(&dec);
                    int cr = chunked_decode(raw.data + hlen, blen, &dec, &complete);
                    if (cr < 0) { sb_free(&dec); failed = 1; break; }
                    if (complete) {
                        /* body lives in dec; stash it below */
                        char *status = memmem(raw.data, hlen, "\r\n", 2);
                        int code = 0;
                        if (status) {
                            const char *sp = memchr(raw.data, ' ', hlen);
                            if (sp) code = atoi(sp + 1);
                        }
                        close(s);
                        sb_free(&raw);
                        r->status = code;
                        r->body = dec.data ? dec.data : xstrdup("");
                        r->len = dec.len;
                        return;
                    }
                    sb_free(&dec);
                } else if (clen >= 0) {
                    if ((long long)blen >= clen) {
                        complete = 1;
                        break;
                    }
                }
            }
        }
    }
    close(s);
    if (failed) {
        sb_free(&raw);
        r->transport_err = 1;
        return;
    }
    /* Non-chunked: parse status line and slice to Content-Length if present. */
    if (!raw.data) {
        sb_free(&raw);
        r->transport_err = 1;
        return;
    }
    char *sep = memmem(raw.data, raw.len, "\r\n\r\n", 4);
    if (!sep) {
        sb_free(&raw);
        r->transport_err = 1;
        return;
    }
    size_t hlen = (size_t)(sep - raw.data) + 4;
    size_t blen = raw.len - hlen;
    const char *sp = memchr(raw.data, ' ', hlen);
    int code = sp ? atoi(sp + 1) : 0;
    long long clen = -1;
    int chunked = 0;
    const char *p = raw.data;
    const char *nl = memchr(p, '\n', hlen);
    if (nl) p = nl + 1;
    while (p < sep) {
        const char *le = memchr(p, '\n', (size_t)(sep - p));
        if (!le) break;
        size_t ll = (size_t)(le - p);
        if (ll && p[ll - 1] == '\r') ll--;
        if (ll > 18 && !strncasecmp(p, "transfer-encoding:", 18)) {
            if (memmem(p + 18, ll - 18, "chunked", 7)) chunked = 1;
        } else if (ll > 15 && !strncasecmp(p, "content-length:", 15)) {
            const char *v = p + 15;
            while (v < p + ll && (*v == ' ' || *v == '\t')) v++;
            long long cv = 0;
            int ok = 0;
            while (v < p + ll && *v >= '0' && *v <= '9') { cv = cv * 10 + (*v - '0'); ok = 1; v++; }
            if (ok) clen = cv;
        }
        p = le + 1;
    }
    if (chunked) {
        sbuf dec;
        sb_init(&dec);
        int cr = chunked_decode(raw.data + hlen, blen, &dec, &complete);
        if (cr == 0 && complete) {
            r->status = code;
            r->body = dec.data ? dec.data : xstrdup("");
            r->len = dec.len;
        } else {
            sb_free(&dec);
            r->transport_err = 1;
        }
        sb_free(&raw);
        return;
    }
    if (clen >= 0 && (long long)blen > clen) blen = (size_t)clen;
    char *resp_body = malloc(blen + 1);
    if (!resp_body) abort();
    memcpy(resp_body, raw.data + hlen, blen);
    resp_body[blen] = '\0';
    sb_free(&raw);
    r->status = code;
    r->body = resp_body;
    r->len = blen;
}

/* GET a JSON endpoint; returns parsed doc or NULL. On HTTP/transport error
 * *status_out / *errbody_out are filled for the caller (both optional). */
static json *oc_get_json(const char *path, int timeout_s, int *status_out,
                         char **errbody_out, size_t *errlen_out, int *transport_err) {
    hresp r;
    oc_call("GET", path, NULL, 0, timeout_s, &r);
    if (transport_err) *transport_err = r.transport_err;
    if (status_out) *status_out = r.status;
    if (r.transport_err || r.status < 200 || r.status >= 300) {
        if (errbody_out) {
            *errbody_out = r.body;
            if (errlen_out) *errlen_out = r.len;
            r.body = NULL;
        }
        hresp_free(&r);
        return NULL;
    }
    if (errbody_out) *errbody_out = NULL;
    json *doc = r.len ? json_parse(r.body, r.len) : NULL;
    hresp_free(&r);
    return doc;
}

/* ---- opencode process management --------------------------------------- */

static pthread_mutex_t g_oc_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_oc_status[32] = "stopped";
static pid_t g_oc_pid = 0;

static void set_oc_status(const char *s) {
    pthread_mutex_lock(&g_oc_lock);
    snprintf(g_oc_status, sizeof g_oc_status, "%s", s);
    pthread_mutex_unlock(&g_oc_lock);
}

static void get_oc_status(char *out, size_t sz) {
    pthread_mutex_lock(&g_oc_lock);
    snprintf(out, sz, "%s", g_oc_status);
    pthread_mutex_unlock(&g_oc_lock);
}

typedef struct {
    int ok;
    char version[128];
    char hostname[256];
} oc_health_t;

static int oc_health(oc_health_t *h) {
    memset(h, 0, sizeof *h);
    json *doc = oc_get_json("/api/info", 3, NULL, NULL, NULL, NULL);
    if (!doc) return 0;
    const char *v = json_get_str(doc, "version");
    const char *hn = json_get_str(doc, "hostname");
    snprintf(h->version, sizeof h->version, "%s", v && *v ? v : "unknown");
    snprintf(h->hostname, sizeof h->hostname, "%s", hn ? hn : "");
    json_free(doc);
    h->ok = 1;
    return 1;
}

static int path_executable(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

/* shutil.which("opencode") */ 
static int which_opencode(char *out, size_t sz) {
    const char *path = getenv("PATH");
    if (path) {
        const char *p = path;
        while (*p) {
            const char *colon = strchr(p, ':');
            size_t len = colon ? (size_t)(colon - p) : strlen(p);
            if (len > 0 && len < PATH_MAX) {
                char cand[PATH_MAX * 2];
                char dir[PATH_MAX];
                memcpy(dir, p, len);
                dir[len] = '\0';
                snprintf(cand, sizeof cand, "%s/opencode", dir);
                if (path_executable(cand)) {
                    snprintf(out, sz, "%.*s", (int)sz - 1, cand);
                    return 1;
                }
            }
            if (!colon) break;
            p = colon + 1;
        }
    }
    if (path_executable("/usr/bin/opencode")) {
        snprintf(out, sz, "%s", "/usr/bin/opencode");
        return 1;
    }
    return 0;
}

/* Idempotent start of `opencode serve` on :4096. wait_s is how long to give it
 * to answer /api/info before reporting failure (45s in the Python). On failure
 * err (if given) gets the same human message the Python returned. */
static int oc_ensure(int wait_s, oc_health_t *h, char *err, size_t errsz) {
    if (err && errsz) err[0] = '\0';
    if (oc_health(h)) {
        set_oc_status("connected");
        return 1;
    }
    pthread_mutex_lock(&g_oc_lock);
    if (oc_health(h)) {
        snprintf(g_oc_status, sizeof g_oc_status, "%s", "connected");
        pthread_mutex_unlock(&g_oc_lock);
        return 1;
    }
    snprintf(g_oc_status, sizeof g_oc_status, "%s", "starting");

    char binary[PATH_MAX];
    if (!which_opencode(binary, sizeof binary)) snprintf(binary, sizeof binary, "%s", "/usr/bin/opencode");

    int logfd = open(g_oclog, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (logfd < 0) {
        snprintf(g_oc_status, sizeof g_oc_status, "%s", "failed");
        if (err) snprintf(err, errsz, "opencode could not be started on this PC.");
        pthread_mutex_unlock(&g_oc_lock);
        return 0;
    }
    time_t now = time(NULL);
    char stamp[64];
    ctime_r(&now, stamp);
    /* Same banner shape as the Python, newline from ctime included. */
    dprintf(logfd, "\n=== opencode serve started by Muse IDE %s ===\n", stamp);

    /* Build child env in the parent: the child only gets to call
     * async-signal-safe functions between fork and exec. */
    char tok[128];
    oc_token(tok);
    const char *home = getenv("HOME");
    char newpath[PATH_MAX * 2];
    const char *oldpath = getenv("PATH");
    snprintf(newpath, sizeof newpath, "%s/.bun/bin:%s", home ? home : "", oldpath ? oldpath : "");
    size_t envc = 0;
    for (char **e = environ; *e; e++) envc++;
    char **envp = calloc(envc + 4, sizeof *envp);
    if (!envp) abort();
    size_t ei = 0;
    for (char **e = environ; *e; e++) {
        if (!strncmp(*e, "PATH=", 5) || !strncmp(*e, "OPENCODE_SERVER_PASSWORD=", 25)) continue;
        envp[ei++] = *e;
    }
    char *pathkv = malloc(strlen(newpath) + 6);
    sprintf(pathkv, "PATH=%s", newpath);
    char *pwdlv = malloc(strlen(tok) + 32);
    sprintf(pwdlv, "OPENCODE_SERVER_PASSWORD=%s", tok);
    envp[ei++] = pathkv;
    envp[ei++] = pwdlv;
    envp[ei] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        snprintf(g_oc_status, sizeof g_oc_status, "%s", "failed");
        if (err) snprintf(err, errsz, "opencode could not be started on this PC.");
        free(envp);
        free(pathkv);
        free(pwdlv);
        close(logfd);
        pthread_mutex_unlock(&g_oc_lock);
        return 0;
    }
    if (pid == 0) {
        setsid();
        if (chdir(g_ocdir) != 0) _exit(127);
        dup2(logfd, 1);
        dup2(logfd, 2);
        close(logfd);
        char *argv[] = {binary, "serve", "--port", "4096", "--hostname", "127.0.0.1", NULL};
        execvpe(binary, argv, envp);
        _exit(127);
    }
    close(logfd);
    free(envp);
    free(pathkv);
    free(pwdlv);
    g_oc_pid = pid;

    int up = 0;
    double deadline = mono_now() + (double)wait_s;
    while (mono_now() < deadline) {
        if (oc_health(h)) { up = 1; break; }
        if (g_oc_pid > 0) {
            int st;
            pid_t r = waitpid(g_oc_pid, &st, WNOHANG);
            if (r == g_oc_pid) { g_oc_pid = 0; break; } /* exited before coming up */
            if (r < 0 && errno == ECHILD) break;
        }
        sleep_ms(1000);
    }
    snprintf(g_oc_status, sizeof g_oc_status, "%s", up ? "connected" : "failed");
    if (!up && err)
        snprintf(err, errsz, "opencode did not come up. Its log is at ~/muse-code/opencode-serve.log");
    pthread_mutex_unlock(&g_oc_lock);
    return up;
}

static void *oc_autostart_thread(void *arg) {
    (void)arg;
    oc_health_t h;
    char err[256];
    oc_ensure(45, &h, err, sizeof err);
    return NULL;
}

/* ~/.local/share/opencode/{auth.json,opencode.db,credential} */
static int auth_store_exists(void) {
    const char *home = getenv("HOME");
    if (!home) return 0;
    const char *names[] = {"auth.json", "opencode.db", "credential", NULL};
    for (int i = 0; names[i]; i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof p, "%s/.local/share/opencode/%s", home, names[i]);
        struct stat st;
        if (stat(p, &st) == 0) return 1;
    }
    return 0;
}

static void provider_plain_error(sbuf *out, const char *detail) {
    char msg[2048] = "";
    if (detail && *detail) {
        json *d = json_parse(detail, strlen(detail));
        if (d && d->type == JSON_OBJ) {
            const char *m = json_get_str(d, "message");
            if (m && *m) snprintf(msg, sizeof msg, "%s", m);
        }
        json_free(d);
    }
    if (msg[0]) sb_printf(out, "The model provider refused the request: %s ", msg);
    sb_puts(out, "So Muse cannot reply yet -- this is about the provider account/subscription on this PC, "
                 "not the IDE. To fix it: open a terminal in ~/muse-code/opencode and run: opencode auth login -- "
                 "then pick a provider with an active account or subscription. After that, this chat will work.");
}

/* Builds the `messages` array (old conv format) and reports the last assistant
 * message's text/error so chat_send can decide what to answer with. */
static void extract_messages(sbuf *conv, json *msgs, sbuf *last_text, sbuf *last_error,
                             int *have_assistant) {
    *have_assistant = 0;
    sb_putc(conv, '[');
    int first = 1;
    if (!msgs || msgs->type != JSON_ARR) {
        sb_putc(conv, ']');
        return;
    }
    for (size_t i = 0; i < msgs->count; i++) {
        json *m = msgs->items[i];
        if (!m || m->type != JSON_OBJ) continue;
        const char *t = json_get_str(m, "type");
        if (!t) continue;
        if (!strcmp(t, "user")) {
            const char *text = json_get_str(m, "text");
            if (!first) sb_putc(conv, ',');
            first = 0;
            sb_puts(conv, "{\"role\":\"user\",\"text\":");
            sb_json_cstr(conv, text ? text : "");
            sb_putc(conv, '}');
        } else if (!strcmp(t, "assistant")) {
            sbuf parts, err;
            sb_init(&parts);
            sb_init(&err);
            json *content = json_get(m, "content");
            if (content && content->type == JSON_ARR) {
                for (size_t k = 0; k < content->count; k++) {
                    json *c = content->items[k];
                    if (!c || c->type != JSON_OBJ) continue;
                    const char *ct = json_get_str(c, "type");
                    if (ct && !strcmp(ct, "text")) {
                        const char *tx = json_get_str(c, "text");
                        if (tx) sb_puts(&parts, tx);
                    }
                }
            }
            json *e = json_get(m, "error");
            if (e && e->type != JSON_NULL) {
                sbuf d;
                sb_init(&d);
                sb_json_dump(&d, e);
                size_t cut = utf8_prefix(d.data ? d.data : "", d.len, 500);
                sb_putn(&err, d.data ? d.data : "", cut);
                sb_free(&d);
            }
            if (!first) sb_putc(conv, ',');
            first = 0;
            sb_puts(conv, "{\"role\":\"assistant\",\"text\":");
            sb_json_str(conv, parts.data ? parts.data : "", parts.len);
            sb_puts(conv, ",\"error\":");
            sb_json_str(conv, err.data ? err.data : "", err.len);
            sb_putc(conv, '}');

            sb_free(last_text);
            sb_init(last_text);
            if (parts.data) sb_putn(last_text, parts.data, parts.len);
            sb_free(last_error);
            sb_init(last_error);
            if (err.data) sb_putn(last_error, err.data, err.len);
            *have_assistant = 1;
            sb_free(&parts);
            sb_free(&err);
        }
        /* "synthetic" / "system" and anything unknown: skipped, like before. */
    }
    sb_putc(conv, ']');
}

/* ---- filesystem helpers ------------------------------------------------ */

static int mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t len = strlen(tmp);
    if (len == 0) return 0;
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int write_file_full(const char *path, const char *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) return -1;
    ssize_t w = write(fd, data, len);
    int saved = errno;
    close(fd);
    if (w < 0 || (size_t)w != len) {
        errno = saved ? saved : EIO;
        return -1;
    }
    return 0;
}

static int read_file_full(const char *path, char **data, size_t *len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz + 1);
    if (!buf) abort();
    size_t got = 0;
    while (got < sz) {
        ssize_t n = read(fd, buf + got, sz - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            int saved = errno;
            free(buf);
            close(fd);
            errno = saved;
            return -1;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    *data = buf;
    *len = got;
    return 0;
}

static int remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child[PATH_MAX];
        path_join(child, sizeof child, path, de->d_name);
        if (remove_tree(child) != 0) rc = -1;
    }
    closedir(d);
    if (rmdir(path) != 0) rc = -1;
    return rc;
}

/* ---- GET handlers ------------------------------------------------------ */

static void get_static_file(int fd, const char *relpath) {
    char full[PATH_MAX];
    path_join(full, sizeof full, g_static, relpath);
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
        send_json_err(fd, 404, "not found");
        return;
    }
    size_t len = 0;
    char *data = NULL;
    if (read_file_full(full, &data, &len) != 0) {
        send_json_err(fd, 500, "IDE page missing");
        return;
    }
    const char *ctype = "application/javascript";
    size_t nl = strlen(relpath);
    if (nl > 4 && !strcmp(relpath + nl - 4, ".css")) ctype = "text/css";
    send_http(fd, 200, ctype, data, len);
    free(data);
}

static void get_index(int fd) {
    char full[PATH_MAX];
    path_join(full, sizeof full, g_static, "index.html");
    size_t len = 0;
    char *data = NULL;
    if (read_file_full(full, &data, &len) != 0) {
        send_json_err(fd, 500, "IDE page missing");
        return;
    }
    send_http(fd, 200, "text/html", data, len);
    free(data);
}

static int name_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void get_list(int fd, const char *query) {
    char *rel = query_param(query, "path");
    char *full = confined(rel ? rel : "");
    free(rel);
    if (!full) {
        send_json_err(fd, 403, "outside root");
        return;
    }
    DIR *d = opendir(full);
    if (!d) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(errno));
        send_json_err(fd, 400, msg);
        free(full);
        return;
    }
    char **names = NULL;
    size_t count = 0, capn = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!strcmp(de->d_name, ".git") || !strcmp(de->d_name, "node_modules")) continue;
        if (count == capn) {
            capn = capn ? capn * 2 : 64;
            names = realloc(names, capn * sizeof *names);
            if (!names) abort();
        }
        names[count++] = xstrdup(de->d_name);
    }
    closedir(d);
    if (count) qsort(names, count, sizeof *names, name_cmp);

    sbuf b;
    sb_init(&b);
    char *relfull = rel_to_root(full);
    sb_puts(&b, "{\"path\":");
    sb_json_cstr(&b, relfull);
    free(relfull);
    sb_puts(&b, ",\"items\":[");
    for (size_t i = 0; i < count; i++) {
        char child[PATH_MAX];
        path_join(child, sizeof child, full, names[i]);
        struct stat st;
        int isdir = (stat(child, &st) == 0 && S_ISDIR(st.st_mode));
        char *relp = rel_to_root(child);
        if (i) sb_putc(&b, ',');
        sb_puts(&b, "{\"name\":");
        sb_json_cstr(&b, names[i]);
        sb_printf(&b, ",\"dir\":%s,\"path\":", isdir ? "true" : "false");
        sb_json_cstr(&b, relp);
        sb_putc(&b, '}');
        free(relp);
        free(names[i]);
    }
    free(names);
    sb_puts(&b, "]}");
    send_json_buf(fd, 200, &b);
    sb_free(&b);
    free(full);
}

static void get_file(int fd, const char *query) {
    char *p = query_param(query, "path");
    char *full = confined(p ? p : "");
    free(p);
    if (!full) {
        send_json_err(fd, 404, "not found");
        return;
    }
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
        send_json_err(fd, 404, "not found");
        free(full);
        return;
    }
    size_t len = 0;
    char *data = NULL;
    if (read_file_full(full, &data, &len) != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(errno));
        send_json_err(fd, 400, msg);
        free(full);
        return;
    }
    sbuf b;
    sb_init(&b);
    char *relf = rel_to_root(full);
    sb_puts(&b, "{\"path\":");
    sb_json_cstr(&b, relf);
    free(relf);
    sb_puts(&b, ",\"content\":");
    sb_json_str(&b, data, len);
    sb_putc(&b, '}');
    send_json_buf(fd, 200, &b);
    sb_free(&b);
    free(data);
    free(full);
}

static void get_opencode_health(int fd) {
    oc_health_t h;
    int ok = oc_health(&h);
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"ok\":");
    sb_puts(&b, ok ? "true" : "false");
    if (ok) {
        sb_puts(&b, ",\"status\":\"connected\",\"version\":");
        sb_json_cstr(&b, h.version);
        sb_puts(&b, ",\"hostname\":");
        sb_json_cstr(&b, h.hostname);
        long providers = -1;
        json *doc = oc_get_json("/api/provider", 5, NULL, NULL, NULL, NULL);
        if (doc) {
            json *data = json_get(doc, "data");
            if (data && data->type == JSON_ARR) providers = (long)data->count;
            json_free(doc);
        }
        if (providers >= 0) sb_printf(&b, ",\"providers\":%ld", providers);
        else sb_puts(&b, ",\"providers\":null");
    } else {
        char stat[32];
        get_oc_status(stat, sizeof stat);
        sb_puts(&b, ",\"status\":");
        sb_json_cstr(&b, stat);
    }
    sb_printf(&b, ",\"authStore\":%s}", auth_store_exists() ? "true" : "false");
    send_json_buf(fd, 200, &b);
    sb_free(&b);
}

/* grep -rnI -e Q ... . -- one JSON result per matching line, first 100. */
static void get_search(int fd, const char *query) {
    char *qraw = query_param(query, "q");
    char *q = strip_dup(qraw ? qraw : "");
    free(qraw);
    if (!q[0]) {
        free(q);
        send_json_err(fd, 400, "empty query");
        return;
    }
    char *argv[] = {"grep", "-rnI", "-e", q, "--exclude-dir=.git", "--exclude-dir=node_modules",
                    "--exclude-dir=dist", ".", NULL};
    proc_result pr;
    if (access(g_root, X_OK | R_OK) != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(errno));
        send_json_err(fd, 500, msg);
        free(q);
        return;
    }
    if (run_proc(argv, g_root, 30, 0, 4u << 20, 0, &pr) != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(pr.spawn_err));
        send_json_err(fd, 500, msg);
        free(q);
        return;
    }
    sbuf b;
    sb_init(&b);
    if (pr.timed_out) {
        sb_puts(&b, "{\"query\":");
        sb_json_cstr(&b, q);
        sb_puts(&b, ",\"results\":[],\"error\":\"search timed out\"}");
        send_json_buf(fd, 200, &b);
        sb_free(&b);
        free(q);
        proc_result_free(&pr);
        return;
    }
    sb_puts(&b, "{\"query\":");
    sb_json_cstr(&b, q);
    sb_puts(&b, ",\"results\":[");
    int nres = 0;
    const char *data = pr.out ? pr.out : "";
    size_t len = pr.outlen;
    size_t pos = 0;
    while (pos < len && nres < 100) {
        const char *nl = memchr(data + pos, '\n', len - pos);
        size_t eol = nl ? (size_t)(nl - (data + pos)) + pos : len;
        size_t llen = eol - pos;
        if (llen > 2 && data[pos] == '.' && data[pos + 1] == '/') {
            /* ^\./(.*?):(\d+):(.*)$ -- scan for the first :digits: */
            size_t k;
            size_t split = 0, numstart = 0, numend = 0;
            int found = 0;
            for (k = pos + 2; k + 2 < eol; k++) {
                if (data[k] != ':') continue;
                if (!isdigit((unsigned char)data[k + 1])) continue;
                size_t j = k + 1;
                while (j < eol && isdigit((unsigned char)data[j])) j++;
                if (j < eol && data[j] == ':') {
                    split = k;
                    numstart = k + 1;
                    numend = j;
                    found = 1;
                    break;
                }
            }
            if (found) {
                size_t pathlen = split - (pos + 2);
                size_t lineno = 0;
                for (size_t j = numstart; j < numend; j++) lineno = lineno * 10 + (size_t)(data[j] - '0');
                const char *text = data + numend + 1;
                size_t textlen = eol - (numend + 1);
                textlen = utf8_prefix(text, textlen, 200);
                if (nres) sb_putc(&b, ',');
                sb_puts(&b, "{\"path\":");
                sb_json_str(&b, data + pos + 2, pathlen);
                sb_printf(&b, ",\"line\":%zu,\"text\":", lineno);
                sb_json_str(&b, text, textlen);
                sb_putc(&b, '}');
                nres++;
            }
        }
        pos = nl ? eol + 1 : len;
    }
    sb_puts(&b, "]}");
    send_json_buf(fd, 200, &b);
    sb_free(&b);
    proc_result_free(&pr);
    free(q);
}

/* git -C <ocdir> ...; empty string on any failure, like the Python helper. */
static void git_out(const char *a1, const char *a2, const char *a3, char **out) {
    char *argv[8];
    int argc = 0;
    argv[argc++] = "git";
    argv[argc++] = "-C";
    argv[argc++] = g_ocdir;
    if (a1) argv[argc++] = (char *)a1;
    if (a2) argv[argc++] = (char *)a2;
    if (a3) argv[argc++] = (char *)a3;
    argv[argc] = NULL;
    proc_result pr;
    if (run_proc(argv, NULL, 15, 0, 1u << 20, 0, &pr) != 0) {
        *out = xstrdup("");
        return;
    }
    if (pr.timed_out) {
        *out = xstrdup("");
        proc_result_free(&pr);
        return;
    }
    *out = strip_dup(pr.out ? pr.out : "");
    proc_result_free(&pr);
}

static void get_git(int fd) {
    char *branch = NULL, *status = NULL, *last = NULL;
    git_out("branch", "--show-current", NULL, &branch);
    git_out("status", "--short", NULL, &status);
    /* log -1 --format=%h %s arrives as one argument -- git_out takes up to 3
     * flags, so pass the format as a single arg here. */
    {
        char *argv[] = {"git", "-C", g_ocdir, "log", "-1", "--format=%h %s", NULL};
        proc_result pr;
        if (run_proc(argv, NULL, 15, 0, 1u << 20, 0, &pr) == 0 && !pr.timed_out) {
            last = strip_dup(pr.out ? pr.out : "");
        } else {
            last = xstrdup("");
        }
        proc_result_free(&pr);
    }
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"branch\":");
    sb_json_cstr(&b, branch);
    sb_puts(&b, ",\"status\":");
    sb_json_cstr(&b, status);
    sb_puts(&b, ",\"lastCommit\":");
    sb_json_cstr(&b, last);
    sb_puts(&b, ",\"repo\":");
    sb_json_cstr(&b, g_ocdir);
    sb_putc(&b, '}');
    send_json_buf(fd, 200, &b);
    sb_free(&b);
    free(branch);
    free(status);
    free(last);
}

/* ---- POST handlers ----------------------------------------------------- */

static void post_save(int fd, json *data) {
    const char *p = json_get_str(data, "path");
    if (!p) p = "";
    char *full = confined(p);
    if (!full) {
        send_json_err(fd, 403, "outside root");
        return;
    }
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", full);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) *slash = '\0';
    if (mkdir_p(dir) != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(errno));
        send_json_err(fd, 500, msg);
        free(full);
        return;
    }
    const char *content = json_get_str(data, "content");
    if (!content) content = "";
    if (write_file_full(full, content, strlen(content)) != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(errno));
        send_json_err(fd, 500, msg);
        free(full);
        return;
    }
    char *rel = rel_to_root(full);
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"ok\":true,\"path\":");
    sb_json_cstr(&b, rel);
    sb_putc(&b, '}');
    send_json_buf(fd, 200, &b);
    sb_free(&b);
    free(rel);
    free(full);
}

static void post_create(int fd, json *data) {
    const char *p = json_get_str(data, "path");
    if (!p) p = "";
    char *full = confined(p);
    if (!full) {
        send_json_err(fd, 403, "outside root");
        return;
    }
    struct stat st;
    if (stat(full, &st) == 0) {
        send_json_err(fd, 400, "already exists");
        free(full);
        return;
    }
    const char *kind = json_get_str(data, "kind");
    int rc = 0;
    if (kind && !strcmp(kind, "folder")) {
        rc = mkdir_p(full);
    } else {
        char dir[PATH_MAX];
        snprintf(dir, sizeof dir, "%s", full);
        char *slash = strrchr(dir, '/');
        if (slash && slash != dir) *slash = '\0';
        rc = mkdir_p(dir);
        if (rc == 0) {
            const char *content = json_get_str(data, "content");
            if (!content) content = "";
            rc = write_file_full(full, content, strlen(content));
        }
    }
    if (rc != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(errno));
        send_json_err(fd, 500, msg);
        free(full);
        return;
    }
    char *rel = rel_to_root(full);
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"ok\":true,\"path\":");
    sb_json_cstr(&b, rel);
    sb_putc(&b, '}');
    send_json_buf(fd, 200, &b);
    sb_free(&b);
    free(rel);
    free(full);
}

static void post_delete(int fd, json *data) {
    const char *p = json_get_str(data, "path");
    if (!p) p = "";
    char *full = confined(p);
    if (!full || !strcmp(full, g_root_real)) {
        send_json_err(fd, 403, "bad path");
        free(full);
        return;
    }
    struct stat st;
    if (stat(full, &st) != 0) {
        send_json_err(fd, 404, "not found");
        free(full);
        return;
    }
    int rc = S_ISDIR(st.st_mode) ? remove_tree(full) : unlink(full);
    if (rc != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(errno));
        send_json_err(fd, 500, msg);
        free(full);
        return;
    }
    char *rel = rel_to_root(full);
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"ok\":true,\"path\":");
    sb_json_cstr(&b, rel);
    sb_putc(&b, '}');
    send_json_buf(fd, 200, &b);
    sb_free(&b);
    free(rel);
    free(full);
}

static void post_run(int fd, json *data) {
    const char *cmd_in = json_get_str(data, "cmd");
    char *cmd = strip_dup(cmd_in ? cmd_in : "");
    if (!cmd[0]) {
        free(cmd);
        send_json_err(fd, 400, "empty cmd");
        return;
    }
    if (access(g_root, X_OK | R_OK) != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(errno));
        send_json_err(fd, 500, msg);
        free(cmd);
        return;
    }
    char *argv[] = {"/bin/sh", "-c", cmd, NULL};
    proc_result pr;
    if (run_proc(argv, g_root, 60, 1, 8u << 20, 1, &pr) != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", strerror(pr.spawn_err));
        send_json_err(fd, 500, msg);
        free(cmd);
        return;
    }
    sbuf b;
    sb_init(&b);
    if (pr.timed_out) {
        sb_puts(&b, "{\"code\":-1,\"out\":\"TIMEOUT after 60s\"}");
    } else {
        size_t keep = pr.outlen;
        const char *start = pr.out ? pr.out : "";
        if (keep > 20000) {
            start += keep - 20000;
            keep = 20000;
            /* don't start in the middle of a UTF-8 character */
            while (keep > 1 && ((unsigned char)*start & 0xC0) == 0x80) { start++; keep--; }
        }
        sb_printf(&b, "{\"code\":%d,\"out\":", pr.rc);
        sb_json_str(&b, start, keep);
        sb_putc(&b, '}');
    }
    send_json_buf(fd, 200, &b);
    sb_free(&b);
    proc_result_free(&pr);
    free(cmd);
}

static void sb_field_limited(sbuf *b, const json *data, const char *key, size_t limit) {
    json *v = json_get(data, key);
    if (!v) {
        sb_puts(b, "\"\"");
        return;
    }
    if (v->type == JSON_STR) {
        size_t n = utf8_prefix(v->str, v->str_len, limit);
        sb_json_str(b, v->str, n);
    } else {
        sbuf d;
        sb_init(&d);
        sb_json_dump(&d, v);
        size_t n = utf8_prefix(d.data ? d.data : "", d.len, limit);
        sb_json_str(b, d.data ? d.data : "", n);
        sb_free(&d);
    }
}

static void post_log(int fd, json *data) {
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);

    sbuf line;
    sb_init(&line);
    sb_puts(&line, "{\"ts\":");
    sb_json_cstr(&line, ts);
    sb_puts(&line, ",\"event\":");
    sb_field_limited(&line, data, "event", 80);
    sb_puts(&line, ",\"title\":");
    sb_field_limited(&line, data, "title", 200);
    sb_puts(&line, ",\"host\":");
    sb_field_limited(&line, data, "host", 120);
    sb_puts(&line, ",\"error\":");
    sb_field_limited(&line, data, "error", 500);
    sb_puts(&line, ",\"src\":\"renderer\"}\n");

    int rc = 0;
    int saved = 0;
    int f = open(g_muselog, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (f < 0) {
        rc = -1;
        saved = errno;
    } else {
        write_all(f, line.data ? line.data : "", line.len);
        if (close(f) != 0) {
            rc = -1;
            saved = errno;
        }
    }
    sb_free(&line);
    if (rc) {
        sbuf b;
        sb_init(&b);
        sb_puts(&b, "{\"error\":");
        char msg[256];
        snprintf(msg, sizeof msg, "%s", strerror(saved));
        sb_json_str(&b, msg, utf8_prefix(msg, strlen(msg), 200));
        sb_putc(&b, '}');
        send_json_buf(fd, 500, &b);
        sb_free(&b);
        return;
    }
    send_http(fd, 200, "application/json", "{\"ok\":true}", 11);
}

static void post_opencode_start(int fd) {
    oc_health_t h;
    char err[256];
    int ok = oc_ensure(45, &h, err, sizeof err);
    sbuf b;
    sb_init(&b);
    if (ok) {
        sb_puts(&b, "{\"ok\":true,\"status\":\"connected\",\"version\":");
        sb_json_cstr(&b, h.version);
        sb_puts(&b, ",\"hostname\":");
        sb_json_cstr(&b, h.hostname);
        sb_putc(&b, '}');
    } else {
        sb_puts(&b, "{\"ok\":false,\"status\":\"failed\",\"error\":");
        sb_json_cstr(&b, err[0] ? err : "opencode could not be started on this PC.");
        sb_putc(&b, '}');
    }
    send_json_buf(fd, 200, &b);
    sb_free(&b);
}

static int detail_has_provider_keyword(const char *detail) {
    /* Lowercase copy, then the exact keyword list from the Python. */
    size_t n = strlen(detail);
    char *low = malloc(n + 1);
    if (!low) abort();
    for (size_t i = 0; i < n; i++) low[i] = (char)tolower((unsigned char)detail[i]);
    low[n] = '\0';
    static const char *keys[] = {"provider", "model", "auth", "credential", "api key", "apikey", NULL};
    int hit = 0;
    for (int i = 0; keys[i]; i++) {
        if (strstr(low, keys[i])) { hit = 1; break; }
    }
    free(low);
    return hit;
}

static void send_chat_error(int fd, sbuf *conv, const char *sid, const char *error_type,
                            const char *errmsg, const char *detail) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"ok\":false");
    if (sid) {
        sb_puts(&b, ",\"sessionID\":");
        sb_json_cstr(&b, sid);
    }
    if (error_type) {
        sb_puts(&b, ",\"errorType\":");
        sb_json_cstr(&b, error_type);
    }
    sb_puts(&b, ",\"error\":");
    sb_json_cstr(&b, errmsg);
    if (detail) {
        sb_puts(&b, ",\"detail\":");
        sb_json_str(&b, detail, utf8_prefix(detail, strlen(detail), 1000));
    }
    if (conv && conv->len) {
        sb_puts(&b, ",\"messages\":");
        sb_putn(&b, conv->data ? conv->data : "", conv->len);
    }
    sb_putc(&b, '}');
    send_json_buf(fd, 200, &b);
    sb_free(&b);
}

static void post_chat_send(int fd, json *data) {
    const char *text_in = json_get_str(data, "text");
    char *text = strip_dup(text_in ? text_in : "");
    if (!text[0]) {
        free(text);
        send_json_err(fd, 400, "empty message");
        return;
    }
    oc_health_t h;
    char oc_err[256];
    if (!oc_ensure(45, &h, oc_err, sizeof oc_err)) {
        free(text);
        send_chat_error(fd, NULL, NULL, NULL, oc_err[0] ? oc_err : "opencode is not running.", NULL);
        return;
    }
    const char *sid_in = json_get_str(data, "sessionID");
    char sid[256] = "";
    if (sid_in) snprintf(sid, sizeof sid, "%s", sid_in);

    if (!sid[0]) {
        char loc[PATH_MAX + 64];
        snprintf(loc, sizeof loc, "%s", g_ocdir);
        sbuf req;
        sb_init(&req);
        sb_puts(&req, "{\"title\":\"Muse IDE chat\",\"location\":{\"directory\":");
        sb_json_cstr(&req, loc);
        sb_puts(&req, "}}");
        hresp r;
        oc_call("POST", "/api/session", req.data, req.len, 15, &r);
        sb_free(&req);
        if (!r.transport_err && r.status >= 200 && r.status < 300) {
            json *doc = r.len ? json_parse(r.body, r.len) : NULL;
            if (doc) {
                json *d = json_get(doc, "data");
                const char *id = json_get_str(d, "id");
                if (id) snprintf(sid, sizeof sid, "%s", id);
                json_free(doc);
            }
        }
        hresp_free(&r);
        if (!sid[0]) {
            free(text);
            send_chat_error(fd, NULL, NULL, NULL, "opencode did not create a session.", NULL);
            return;
        }
    }

    /* POST /api/session/<sid>/prompt {"text": text} */
    char path[512];
    sbuf preq;
    sb_init(&preq);
    sb_puts(&preq, "{\"text\":");
    sb_json_cstr(&preq, text);
    sb_puts(&preq, "}");
    snprintf(path, sizeof path, "/api/session/%s/prompt", sid);
    hresp pr;
    oc_call("POST", path, preq.data, preq.len, 30, &pr);
    sb_free(&preq);

    if (pr.transport_err) {
        /* urllib.error.URLError path in the Python. */
        hresp_free(&pr);
        free(text);
        send_chat_error(fd, NULL, NULL, NULL,
                        "opencode stopped responding. Use Connect opencode to restart it.", NULL);
        return;
    }
    if (pr.status < 200 || pr.status >= 300) {
        size_t dlen = pr.len > 1000 ? 1000 : pr.len;
        char *detail = malloc(dlen + 1);
        if (!detail) abort();
        memcpy(detail, pr.body ? pr.body : "", dlen);
        detail[dlen] = '\0';
        hresp_free(&pr);
        if (detail_has_provider_keyword(detail)) {
            sbuf msg;
            sb_init(&msg);
            provider_plain_error(&msg, detail);
            send_chat_error(fd, NULL, sid, "provider", msg.data ? msg.data : "", detail);
            sb_free(&msg);
        } else {
            send_chat_error(fd, NULL, sid, NULL, "opencode rejected the message.", detail);
        }
        free(detail);
        free(text);
        return;
    }
    hresp_free(&pr);

    /* Wait for the agent to finish; failures here are ignored, the message
     * list read below is the source of truth. */
    snprintf(path, sizeof path, "/api/experimental/session/%s/wait", sid);
    hresp wr;
    oc_call("POST", path, "{}", 2, 150, &wr);
    hresp_free(&wr);

    snprintf(path, sizeof path, "/api/session/%s/message", sid);
    json *msgs_doc = oc_get_json(path, 15, NULL, NULL, NULL, NULL);
    json *data_arr = NULL;
    if (msgs_doc && msgs_doc->type == JSON_OBJ) data_arr = json_get(msgs_doc, "data");
    sbuf conv, last_text, last_error;
    sb_init(&conv);
    sb_init(&last_text);
    sb_init(&last_error);
    int have_assistant = 0;
    extract_messages(&conv, data_arr, &last_text, &last_error, &have_assistant);
    json_free(msgs_doc);

    const char *reply = last_text.data ? last_text.data : "";
    const char *lerr = last_error.data ? last_error.data : "";

    if (lerr[0]) {
        sbuf msg;
        sb_init(&msg);
        provider_plain_error(&msg, lerr);
        send_chat_error(fd, &conv, sid, "provider", msg.data ? msg.data : "", lerr);
        sb_free(&msg);
        goto done;
    }
    if (!reply[0]) {
        long providers = -1;
        json *pdoc = oc_get_json("/api/provider", 5, NULL, NULL, NULL, NULL);
        if (pdoc) {
            json *d = json_get(pdoc, "data");
            if (d && d->type == JSON_ARR) providers = (long)d->count;
            json_free(pdoc);
        }
        if (providers == 0) {
            sbuf msg;
            sb_init(&msg);
            provider_plain_error(&msg, NULL);
            send_chat_error(fd, &conv, sid, "provider", msg.data ? msg.data : "", NULL);
            sb_free(&msg);
        } else {
            send_chat_error(fd, &conv, sid, NULL,
                            "The agent finished without a text reply. Try again, or check "
                            "~/muse-code/opencode-serve.log", NULL);
        }
        goto done;
    }
    {
        sbuf b;
        sb_init(&b);
        sb_puts(&b, "{\"ok\":true,\"sessionID\":");
        sb_json_cstr(&b, sid);
        sb_puts(&b, ",\"reply\":");
        sb_json_cstr(&b, reply);
        sb_puts(&b, ",\"messages\":");
        sb_putn(&b, conv.data ? conv.data : "", conv.len);
        sb_putc(&b, '}');
        send_json_buf(fd, 200, &b);
        sb_free(&b);
    }
done:
    sb_free(&conv);
    sb_free(&last_text);
    sb_free(&last_error);
    free(text);
}

/* ---- request dispatch -------------------------------------------------- */

static void handle_request(int fd, const char *method, const char *target,
                           const char *body, size_t bodylen) {
    /* split target into path and query */
    char pathbuf[4096];
    const char *qpos = strchr(target, '?');
    size_t plen = qpos ? (size_t)(qpos - target) : strlen(target);
    if (plen >= sizeof pathbuf) plen = sizeof pathbuf - 1;
    memcpy(pathbuf, target, plen);
    pathbuf[plen] = '\0';
    const char *query = qpos ? qpos + 1 : "";

    json *data = NULL;
    if (body && bodylen) data = json_parse(body, bodylen);

    if (!strcmp(method, "GET")) {
        if (!strcmp(pathbuf, "/") || !strcmp(pathbuf, "/index.html")) get_index(fd);
        else if (!strcmp(pathbuf, "/api/list")) get_list(fd, query);
        else if (!strcmp(pathbuf, "/api/file")) get_file(fd, query);
        else if (!strcmp(pathbuf, "/api/opencode-health")) get_opencode_health(fd);
        else if (!strcmp(pathbuf, "/api/search")) get_search(fd, query);
        else if (!strcmp(pathbuf, "/api/git")) get_git(fd);
        else if (!strncmp(pathbuf, "/vendor/", 8)) {
            const char *slash = strrchr(pathbuf, '/');
            const char *name = slash ? slash + 1 : "";
            if (!name[0]) {
                send_json_err(fd, 404, "not found");
            } else {
                char rel[PATH_MAX];
                snprintf(rel, sizeof rel, "vendor/%s", name);
                get_static_file(fd, rel);
            }
        } else send_json_err(fd, 404, "not found");
    } else if (!strcmp(method, "POST")) {
        if (!strcmp(pathbuf, "/api/save")) post_save(fd, data);
        else if (!strcmp(pathbuf, "/api/create")) post_create(fd, data);
        else if (!strcmp(pathbuf, "/api/delete")) post_delete(fd, data);
        else if (!strcmp(pathbuf, "/api/run")) post_run(fd, data);
        else if (!strcmp(pathbuf, "/api/log")) post_log(fd, data);
        else if (!strcmp(pathbuf, "/api/opencode/start")) post_opencode_start(fd);
        else if (!strcmp(pathbuf, "/api/chat/send")) post_chat_send(fd, data);
        else send_json_err(fd, 404, "not found");
    } else {
        send_json_err(fd, 404, "not found");
    }
    json_free(data);
}

/* ---- connection thread ------------------------------------------------- */

typedef struct {
    int fd;
} conn_arg;

static void *conn_thread(void *arg) {
    conn_arg *ca = arg;
    int fd = ca->fd;
    free(ca);

    /* Read headers. 64KB cap on the header block; the page only sends JSON. */
    sbuf in;
    sb_init(&in);
    char *hdr_end = NULL;
    while (in.len < 65536) {
        char buf[4096];
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n <= 0) break;
        sb_putn(&in, buf, (size_t)n);
        hdr_end = memmem(in.data, in.len, "\r\n\r\n", 4);
        if (hdr_end) break;
    }
    if (!hdr_end) {
        sb_free(&in);
        close(fd);
        return NULL;
    }
    size_t hlen = (size_t)(hdr_end - in.data) + 4;

    char method[16] = "";
    char target[4096] = "";
    {
        const char *line = in.data;
        const char *sp1 = memchr(line, ' ', (size_t)(hdr_end - line));
        if (sp1) {
            size_t mlen = (size_t)(sp1 - line);
            if (mlen >= sizeof method) mlen = sizeof method - 1;
            memcpy(method, line, mlen);
            method[mlen] = '\0';
            const char *tstart = sp1 + 1;
            const char *sp2 = memchr(tstart, ' ', (size_t)(hdr_end - tstart));
            size_t tlen = sp2 ? (size_t)(sp2 - tstart) : (size_t)(hdr_end - tstart);
            /* strip any trailing CR/LF */
            while (tlen > 0 && (tstart[tlen - 1] == '\r' || tstart[tlen - 1] == '\n')) tlen--;
            if (tlen >= sizeof target) tlen = sizeof target - 1;
            memcpy(target, tstart, tlen);
            target[tlen] = '\0';
        }
    }
    size_t content_length = 0;
    {
        const char *p = in.data;
        const char *nl = memchr(p, '\n', (size_t)(hdr_end - p));
        if (nl) p = nl + 1;
        while (p < hdr_end) {
            const char *le = memchr(p, '\n', (size_t)(hdr_end - p));
            if (!le) break;
            size_t ll = (size_t)(le - p);
            if (ll > 15 && !strncasecmp(p, "content-length:", 15)) {
                const char *v = p + 15;
                while (v < le && (*v == ' ' || *v == '\t')) v++;
                size_t cv = 0;
                while (v < le && *v >= '0' && *v <= '9') { cv = cv * 10 + (size_t)(*v - '0'); v++; }
                content_length = cv;
            }
            p = le + 1;
        }
    }
    if (content_length > MAX_REQUEST) {
        send_json_err(fd, 413, "request too large");
        sb_free(&in);
        close(fd);
        return NULL;
    }
    size_t have_body = in.len > hlen ? in.len - hlen : 0;
    sbuf body;
    sb_init(&body);
    if (have_body) sb_putn(&body, in.data + hlen, have_body);
    while (body.len < content_length) {
        char buf[65536];
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n <= 0) break;
        sb_putn(&body, buf, (size_t)n);
    }
    sb_free(&in);

    if (method[0]) handle_request(fd, method, target, body.data, body.len);
    sb_free(&body);
    close(fd);
    return NULL;
}

/* ---- main -------------------------------------------------------------- */

static void resolve_root(void) {
    const char *home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw && pw->pw_dir ? pw->pw_dir : "/";
    }
    snprintf(g_root, sizeof g_root, "%s/muse-code", home);
    char *res = resolve_any(g_root);
    if (res) {
        snprintf(g_root_real, sizeof g_root_real, "%s", res);
        free(res);
    } else {
        snprintf(g_root_real, sizeof g_root_real, "%s", g_root);
    }
    path_join(g_ocdir, sizeof g_ocdir, g_root, "opencode");
    path_join(g_oclog, sizeof g_oclog, g_root, "opencode-serve.log");
    path_join(g_tokenfile, sizeof g_tokenfile, g_root, ".opencode-serve-token");
    path_join(g_muselog, sizeof g_muselog, g_root, "muse-view.log");
}

static void resolve_static(void) {
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) {
        snprintf(g_static, sizeof g_static, "%s", ".");
        return;
    }
    exe[n] = '\0';
    char *slash = strrchr(exe, '/');
    if (slash) *slash = '\0';
    char idx[PATH_MAX];
    path_join(idx, sizeof idx, exe, "index.html");
    if (access(idx, R_OK) == 0) snprintf(g_static, sizeof g_static, "%s", exe);
    else path_join(g_static, sizeof g_static, exe, "static");
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) g_port = atoi(argv[++i]);
    }
    const char *penv = getenv("MUSE_IDE_PORT");
    if (penv && *penv && g_port == 4747) g_port = atoi(penv);

    resolve_root();
    resolve_static();

    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) {
        perror("socket");
        return 1;
    }
    int one = 1;
    /* SO_REUSEADDR only lets us rebind over TIME_WAIT leftovers. It does NOT
     * let two live listeners share the port, which is what the old Python
     * crashed on with a 20-line traceback. */
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)g_port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&sa, sizeof sa) != 0) {
        if (errno == EADDRINUSE) {
            /* Already running is a normal state for a launcher to hit; say so
             * in one line and exit 0 so nothing treats it as a crash. */
            fprintf(stderr, "Muse IDE server: 127.0.0.1:%d is already in use -- "
                            "Muse IDE is already running, not starting a second copy.\n", g_port);
            close(s);
            return 0;
        }
        perror("bind");
        close(s);
        return 1;
    }
    if (listen(s, 128) != 0) {
        perror("listen");
        close(s);
        return 1;
    }
    printf("Muse IDE %s on 127.0.0.1:%d root=%s\n", VERSION, g_port, g_root);
    fflush(stdout);

    pthread_t th;
    if (pthread_create(&th, NULL, oc_autostart_thread, NULL) == 0) pthread_detach(th);

    for (;;) {
        int fd = accept4(s, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (errno == ECONNABORTED) continue;
            perror("accept");
            sleep_ms(100);
            continue;
        }
        conn_arg *ca = malloc(sizeof *ca);
        if (!ca) abort();
        ca->fd = fd;
        pthread_t ct;
        if (pthread_create(&ct, NULL, conn_thread, ca) == 0) {
            pthread_detach(ct);
        } else {
            free(ca);
            close(fd);
        }
    }
}
