/* Main-process side of the touch2key USBIP helper.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "usbip.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

bool t2k_usbip_find_helper(char *out, size_t outlen)
{
    const char *env = getenv("T2K_USBIP_HELPER");
    if (env && *env) {
        if (access(env, X_OK) == 0) {
            snprintf(out, outlen, "%s", env);
            return true;
        }
        if (out && outlen) out[0] = '\0';
        return false;
    }
    char dir[384];
    t2k_self_dir(dir, sizeof(dir));
    char candidate[512];
    snprintf(candidate, sizeof(candidate), "%s/touch2key-usbip-helper", dir);
    if (access(candidate, X_OK) == 0) {
        snprintf(out, outlen, "%s", candidate);
        return true;
    }
    if (access("build/touch2key-usbip-helper", X_OK) == 0) {
        snprintf(out, outlen, "%s", "build/touch2key-usbip-helper");
        return true;
    }
    if (out && outlen) out[0] = '\0';
    return false;
}

static int g_usbip_broker_fd = -1;
static pid_t g_usbip_broker_pid = -1;

static int broker_fd_write(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pf = { .fd = fd, .events = POLLOUT };
            if (poll(&pf, 1, 1000) > 0) continue;
        }
        return -1;
    }
    return 0;
}

static int broker_fd_read_line(int fd, char *out, size_t outlen, int timeout_ms)
{
    if (!out || outlen == 0) return -1;
    uint64_t deadline = t2k_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 5000);
    size_t used = 0;
    while (true) {
        int rem = (int)(deadline > t2k_mono_ms() ? deadline - t2k_mono_ms() : 0);
        if (rem <= 0) return -1;
        struct pollfd pf = { .fd = fd, .events = POLLIN };
        int pr = poll(&pf, 1, rem);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) return -1;
        char ch;
        ssize_t n = read(fd, &ch, 1);
        if (n == 0) return -1;
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        if (ch == '\n') {
            out[used] = '\0';
            return 0;
        }
        if (ch == '\r') continue;
        if (used + 1 >= outlen) return -1;
        out[used++] = ch;
    }
}

static void broker_close_client(void)
{
    if (g_usbip_broker_fd >= 0) {
        close(g_usbip_broker_fd);
        g_usbip_broker_fd = -1;
    }
}

/* Returns 0 = OK (reply holds text), 1 = remote error (reply holds text),
 * -1 = broker transport failure. */
static int broker_request(const char *request, char *reply, size_t reply_len)
{
    if (g_usbip_broker_fd < 0) return -1;
    if (reply && reply_len) reply[0] = '\0';
    char line[640];
    if (snprintf(line, sizeof(line), "%s\n", request) >= (int)sizeof(line)) return -1;
    if (broker_fd_write(g_usbip_broker_fd, line, strlen(line)) != 0) {
        broker_close_client();
        return -1;
    }
    char resp[1024];
    if (broker_fd_read_line(g_usbip_broker_fd, resp, sizeof(resp), 30000) != 0) {
        broker_close_client();
        return -1;
    }
    const char *text = resp;
    int rc = 1;
    if (!strncmp(resp, "OK", 2) && (resp[2] == '\0' || resp[2] == ' ')) {
        rc = 0;
        text = resp + 2;
    } else if (!strncmp(resp, "ERR", 3)) {
        rc = 1;
        text = resp + 3;
    }
    while (*text == ' ') text++;
    if (reply && reply_len) snprintf(reply, reply_len, "%s", text);
    return rc;
}

static bool find_program_in_path(const char *name, char *out, size_t outlen)
{
    if (!name || !*name) return false;
    const char *path = getenv("PATH");
    if (!path || !*path) path = "/usr/local/bin:/usr/bin:/bin";
    const char *p = path;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        char buf[4096];
        if (len > 0 && len + strlen(name) + 2 < sizeof(buf)) {
            memcpy(buf, p, len);
            buf[len] = '/';
            strcpy(buf + len + 1, name);
            if (access(buf, X_OK) == 0) {
                if (out && outlen) snprintf(out, outlen, "%s", buf);
                return true;
            }
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

static int run_capture(char *const argv[], char *out, size_t outlen, int timeout_ms)
{
    if (out && outlen) out[0] = '\0';
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        if (pfd[1] != STDOUT_FILENO && pfd[1] != STDERR_FILENO) close(pfd[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    uint64_t deadline = t2k_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 5000);
    size_t used = 0;
    bool eof = false;
    while (!eof) {
        int rem = (int)(deadline > t2k_mono_ms() ? deadline - t2k_mono_ms() : 0);
        if (rem <= 0) break;
        struct pollfd p = { .fd = pfd[0], .events = POLLIN };
        int pr = poll(&p, 1, rem);
        if (pr <= 0) break;
        char tmp[512];
        ssize_t n = read(pfd[0], tmp, sizeof(tmp));
        if (n > 0) {
            if (used + (size_t)n + 1 < outlen) {
                memcpy(out + used, tmp, (size_t)n);
                used += (size_t)n;
                out[used] = '\0';
            }
        } else if (n == 0) {
            eof = true;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);
    int st = 0;
    uint64_t wait_deadline = t2k_mono_ms() + 1500;
    for (;;) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) break;
        if (r < 0) { st = -1; break; }
        if (t2k_mono_ms() >= wait_deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            break;
        }
        usleep(10000);
    }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return -1;
}

int t2k_usbip_probe(struct t2k_usbip_probe_result *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!t2k_usbip_find_helper(out->helper_path, sizeof(out->helper_path))) {
        snprintf(out->detail, sizeof(out->detail), "USBIP helper executable not found");
        return -1;
    }
    out->helper_available = true;
    char *argv[] = { out->helper_path, "--probe", NULL };
    char text[2048];
    int rc = run_capture(argv, text, sizeof(text), 3000);
    if ((rc != 0 && rc != 1) || !strstr(text, "usbip.vhci=") ||
        !strstr(text, "usbip.vhci_module_file=")) {
        out->helper_available = false;
        snprintf(out->detail, sizeof(out->detail), "USBIP helper probe failed");
        return -1;
    }
    char *line = text;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, "usbip.vhci=", 11) == 0)
            out->vhci_available = atoi(line + 11) != 0;
        else if (strncmp(line, "usbip.privileged=", 17) == 0)
            out->privileged = atoi(line + 17) != 0;
        else if (strncmp(line, "usbip.free_ports=", 17) == 0)
            out->free_ports = atoi(line + 17);
        else if (strncmp(line, "usbip.vhci_loaded=", 18) == 0)
            out->vhci_loaded = atoi(line + 18) != 0;
        else if (strncmp(line, "usbip.vhci_module_file=", 23) == 0)
            out->vhci_module_file = atoi(line + 23) != 0;
        else if (strncmp(line, "usbip.usbip_core_loaded=", 24) == 0)
            out->core_loaded = atoi(line + 24) != 0;
        else if (strncmp(line, "usbip.usbip_core_module_file=", 29) == 0)
            out->core_module_file = atoi(line + 29) != 0;
        else if (strncmp(line, "usbip.sysfs=", 12) == 0)
            snprintf(out->sysfs, sizeof(out->sysfs), "%s", line + 12);
        if (nl) line = nl + 1;
        else break;
    }
    out->loadable = out->vhci_module_file;
    out->pkexec_available = find_program_in_path("pkexec", NULL, 0);
    bool effective_privilege = out->privileged || out->pkexec_available;
    out->available = effective_privilege &&
                     (out->vhci_available ? out->free_ports > 0 : out->loadable);
    if (out->vhci_available && out->free_ports > 0)
        snprintf(out->detail, sizeof(out->detail), "vhci_hcd ready (%d free ports)%s",
                 out->free_ports,
                 (!out->privileged && out->pkexec_available) ? "; pkexec escalation available" : "");
    else if (!effective_privilege)
        snprintf(out->detail, sizeof(out->detail),
                 "USBIP helper lacks attach/detach privilege (pkexec not found)");
    else if (!out->vhci_available && out->loadable)
        snprintf(out->detail, sizeof(out->detail),
                 "vhci_hcd module available but not loaded (%s on attach)",
                 out->privileged ? "auto-load" : "auto-load via pkexec");
    else if (!out->vhci_available)
        snprintf(out->detail, sizeof(out->detail), "vhci_hcd unavailable (not loaded and no .ko found)");
    else
        snprintf(out->detail, sizeof(out->detail), "no free vhci_hcd ports");
    return out->available ? 0 : -1;
}

static bool usbip_use_pkexec(const char *helper, char *pkexec, size_t pkexec_len)
{
    if (geteuid() == 0) return false;
    struct stat st;
    if (stat(helper, &st) == 0 && (st.st_mode & S_ISUID)) return false;
    if (!find_program_in_path("pkexec", pkexec, pkexec_len)) return false;
    /* If the unprivileged helper can already write the vhci sysfs, run it
     * directly and avoid an unnecessary authentication prompt. */
    char text[2048] = "";
    char *argv[] = { (char *)helper, (char *)"--probe", NULL };
    int rc = run_capture(argv, text, sizeof(text), 3000);
    if (rc == 0 && strstr(text, "usbip.privileged=1")) return false;
    return true;
}

static const char *absolute_helper_path(const char *helper, char *buf, size_t buflen)
{
    if (realpath(helper, buf)) return buf;
    if (buf && buflen) snprintf(buf, buflen, "%s", helper);
    return buf;
}

static void gen_broker_token(char out[33])
{
    uint8_t b[16];
    size_t got = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        while (got < sizeof(b)) {
            ssize_t n = read(fd, b + got, sizeof(b) - got);
            if (n > 0) got += (size_t)n;
            else if (n < 0 && errno == EINTR) continue;
            else break;
        }
        close(fd);
    }
    uint64_t seed = t2k_mono_ms() ^ ((uint64_t)getpid() << 32) ^ (uint64_t)time(NULL);
    while (got < sizeof(b)) {
        seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        b[got++] = (uint8_t)(seed >> 33);
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(b); i++) {
        out[i * 2] = hex[b[i] >> 4];
        out[i * 2 + 1] = hex[b[i] & 15];
    }
    out[32] = '\0';
}

/* Authorize privileged vhci attach/detach/unload once at session startup.
 * If the helper is already privileged (root/setuid/writable sysfs) or the
 * kernel has no USBIP vhci support, no authentication prompt is shown. */
int t2k_usbip_preauthorize(void)
{
    if (g_usbip_broker_fd >= 0) return 0;
    char helper[512];
    if (!t2k_usbip_find_helper(helper, sizeof(helper))) return -1;
    char hp[4096], pkexec[512];
    const char *hpath = absolute_helper_path(helper, hp, sizeof(hp));
    if (!usbip_use_pkexec(hpath, pkexec, sizeof(pkexec))) return 0;

    char probe_text[2048] = "";
    char *probe_argv[] = { (char *)hpath, (char *)"--probe", NULL };
    (void)run_capture(probe_argv, probe_text, sizeof(probe_text), 3000);
    if (!strstr(probe_text, "usbip.vhci=1") &&
        !strstr(probe_text, "usbip.vhci_module_file=1")) {
        T2K_INFO("usbip: kernel vhci_hcd unavailable; skipping startup authorization");
        return 0;
    }

    const char *rd = getenv("XDG_RUNTIME_DIR");
    if (!rd || rd[0] != '/' || access(rd, W_OK) != 0) rd = "/tmp";
    char sockpath[108];
    if (snprintf(sockpath, sizeof(sockpath), "%s/touch2key-usbip-%d.sock", rd, (int)getpid())
        >= (int)sizeof(sockpath)) {
        snprintf(sockpath, sizeof(sockpath), "/tmp/touch2key-usbip-%d.sock", (int)getpid());
    }
    unlink(sockpath);
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sockpath);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(lfd, 4) != 0) {
        close(lfd);
        unlink(sockpath);
        return -1;
    }
    chmod(sockpath, 0600);
    char token[33];
    gen_broker_token(token);
    pid_t pid = fork();
    if (pid < 0) {
        close(lfd);
        unlink(sockpath);
        return -1;
    }
    if (pid == 0) {
        char *argv[] = { pkexec, (char *)hpath, (char *)"--broker",
                         (char *)"--socket", sockpath, (char *)"--token", token, NULL };
        execv(pkexec, argv);
        _exit(127);
    }
    int conn = -1;
    uint64_t deadline = t2k_mono_ms() + 120000;
    bool child_done = false;
    uint64_t grace_deadline = 0;
    char expect[64];
    snprintf(expect, sizeof(expect), "HELLO %s", token);
    while (t2k_mono_ms() < deadline) {
        struct pollfd pf = { .fd = lfd, .events = POLLIN };
        int pr = poll(&pf, 1, 100);
        if (pr > 0 && (pf.revents & POLLIN)) {
            int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                char line[128];
                if (broker_fd_read_line(c, line, sizeof(line), 3000) == 0 &&
                    !strcmp(line, expect)) {
                    conn = c;
                    break;
                }
                close(c);
            }
        }
        if (!child_done) {
            int st = 0;
            pid_t r = waitpid(pid, &st, WNOHANG);
            if (r == pid || r < 0) {
                child_done = true;
                grace_deadline = t2k_mono_ms() + 500;
            }
        }
        if (child_done && t2k_mono_ms() >= grace_deadline) break;
    }
    close(lfd);
    unlink(sockpath);
    if (conn < 0) {
        if (!child_done) {
            kill(pid, SIGTERM);
            waitpid(pid, NULL, WNOHANG);
        }
        T2K_WARN("usbip: startup authorization broker unavailable; USBIP switches may prompt");
        return -1;
    }
    fcntl(conn, F_SETFD, FD_CLOEXEC);
    g_usbip_broker_fd = conn;
    g_usbip_broker_pid = pid;
    T2K_INFO("usbip: single-authorization broker ready (pid=%d)", (int)pid);
    return 0;
}

void t2k_usbip_shutdown(void)
{
    broker_close_client();
    if (g_usbip_broker_pid > 0) {
        bool exited = false;
        uint64_t deadline = t2k_mono_ms() + 500;
        while (t2k_mono_ms() < deadline) {
            int st = 0;
            pid_t r = waitpid(g_usbip_broker_pid, &st, WNOHANG);
            if (r == g_usbip_broker_pid || r < 0) { exited = true; break; }
            usleep(10000);
        }
        if (!exited) kill(g_usbip_broker_pid, SIGTERM);
        g_usbip_broker_pid = -1;
    }
}

static int read_exact_timeout(int fd, void *buf, size_t len, int timeout_ms)
{
    uint8_t *p = buf;
    uint64_t deadline = t2k_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 3000);
    while (len > 0) {
        int rem = (int)(deadline > t2k_mono_ms() ? deadline - t2k_mono_ms() : 0);
        if (rem <= 0) return -1;
        struct pollfd pf = { .fd = fd, .events = POLLIN };
        int pr = poll(&pf, 1, rem);
        if (pr <= 0) return -1;
        ssize_t n = read(fd, p, len);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
        } else if (n == 0) {
            return -1;
        } else if (errno != EINTR) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
    }
    return 0;
}

static int hex_or_parse_attach(const char *text, int *port_out,
                               bool *loaded_vhci, bool *loaded_core)
{
    const char *p = strstr(text, "ATTACHED");
    if (!p) return -1;
    p = strstr(p, "vhci_port=");
    if (!p) return -1;
    *port_out = atoi(p + 10);
    if (loaded_vhci) *loaded_vhci = strstr(p, "loaded_vhci=1") != NULL;
    if (loaded_core) *loaded_core = strstr(p, "loaded_core=1") != NULL;
    return *port_out >= 0 ? 0 : -1;
}

int t2k_usbip_attach(int tcp_port, const char *busid, int *out_vhci,
                     bool *out_loaded_vhci, bool *out_loaded_core,
                     char *err, size_t errlen)
{
    if (g_usbip_broker_fd >= 0) {
        char req[128], reply[1024];
        snprintf(req, sizeof(req), "ATTACH %d %s", tcp_port,
                 busid && *busid ? busid : "1-1");
        int br = broker_request(req, reply, sizeof(reply));
        if (br == 0) {
            int vp = -1;
            bool lv = false, lc = false;
            if (hex_or_parse_attach(reply, &vp, &lv, &lc) == 0) {
                if (out_vhci) *out_vhci = vp;
                if (out_loaded_vhci) *out_loaded_vhci = lv;
                if (out_loaded_core) *out_loaded_core = lc;
                return 0;
            }
            if (err && errlen) snprintf(err, errlen, "%s", reply[0] ? reply : "USBIP attach failed");
            return -1;
        }
        if (br == 1) {
            if (err && errlen) snprintf(err, errlen, "%s", reply[0] ? reply : "USBIP attach failed");
            return -1;
        }
    }
    char helper[512];
    if (!t2k_usbip_find_helper(helper, sizeof(helper))) {
        if (err) snprintf(err, errlen, "USBIP helper not found");
        return -1;
    }
    char portbuf[32];
    snprintf(portbuf, sizeof(portbuf), "%d", tcp_port);
    char hp[4096], pkexec[512];
    const char *hpath = absolute_helper_path(helper, hp, sizeof(hp));
    bool escalate = usbip_use_pkexec(hpath, pkexec, sizeof(pkexec));
    char *argv[16];
    int n = 0;
    if (escalate) argv[n++] = pkexec;
    argv[n++] = (char *)hpath;
    argv[n++] = (char *)"--attach";
    argv[n++] = (char *)"--port";
    argv[n++] = portbuf;
    argv[n++] = (char *)"--busid";
    argv[n++] = (char *)(busid && *busid ? busid : "1-1");
    argv[n] = NULL;
    char text[2048] = "";
    int rc = run_capture(argv, text, sizeof(text), escalate ? 120000 : 5000);
    int vhci_port = -1;
    bool lvhci = false, lcore = false;
    if (rc == 0 && hex_or_parse_attach(text, &vhci_port, &lvhci, &lcore) == 0) {
        if (out_vhci) *out_vhci = vhci_port;
        if (out_loaded_vhci) *out_loaded_vhci = lvhci;
        if (out_loaded_core) *out_loaded_core = lcore;
        return 0;
    }
    if (err && errlen) {
        char *nl = strchr(text, '\n');
        if (nl) *nl = '\0';
        snprintf(err, errlen, "%s", text[0] ? text : "USBIP attach failed");
    }
    return -1;
}

int t2k_usbip_detach(int vhci_port, char *err, size_t errlen)
{
    if (vhci_port < 0) return 0;
    if (g_usbip_broker_fd >= 0) {
        char req[64], reply[1024];
        snprintf(req, sizeof(req), "DETACH %d", vhci_port);
        int br = broker_request(req, reply, sizeof(reply));
        if (br == 0) return 0;
        if (br == 1) {
            if (err && errlen) snprintf(err, errlen, "%s", reply[0] ? reply : "USBIP detach failed");
            return -1;
        }
    }
    char helper[512];
    if (!t2k_usbip_find_helper(helper, sizeof(helper))) {
        if (err) snprintf(err, errlen, "USBIP helper not found");
        return -1;
    }
    char portbuf[32];
    snprintf(portbuf, sizeof(portbuf), "%d", vhci_port);
    char hp[4096], pkexec[512];
    const char *hpath = absolute_helper_path(helper, hp, sizeof(hp));
    bool escalate = usbip_use_pkexec(hpath, pkexec, sizeof(pkexec));
    char *argv[8];
    int n = 0;
    if (escalate) argv[n++] = pkexec;
    argv[n++] = (char *)hpath;
    argv[n++] = (char *)"--detach";
    argv[n++] = portbuf;
    argv[n] = NULL;
    char text[1024] = "";
    int rc = run_capture(argv, text, sizeof(text), escalate ? 120000 : 4000);
    if (rc != 0 && err && errlen) {
        char *nl = strchr(text, '\n');
        if (nl) *nl = '\0';
        snprintf(err, errlen, "%s", text[0] ? text : "USBIP detach failed");
    }
    return rc == 0 ? 0 : -1;
}

int t2k_usbip_start(const char *profile, const char *busid,
                    uint32_t busnum, uint32_t devnum,
                    pid_t *out_pid, int *out_w, int *out_r,
                    int *out_vhci_port, bool *out_loaded_vhci,
                    bool *out_loaded_core, char *err, size_t errlen)
{
    char helper[512];
    if (!t2k_usbip_find_helper(helper, sizeof(helper))) {
        if (err) snprintf(err, errlen, "USBIP helper not found");
        return -1;
    }
    int p2c[2], c2p[2];
    /* An editor or a second pad must never inherit a previous helper's
     * write end. Otherwise a hot-unplug cannot signal EOF to that helper. */
    if (pipe2(p2c, O_CLOEXEC) != 0) {
        if (err) snprintf(err, errlen, "pipe failed: %s", strerror(errno));
        return -1;
    }
    if (pipe2(c2p, O_CLOEXEC) != 0) {
        if (err) snprintf(err, errlen, "pipe failed: %s", strerror(errno));
        close(p2c[0]);
        close(p2c[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(p2c[0]); close(p2c[1]); close(c2p[0]); close(c2p[1]);
        if (err) snprintf(err, errlen, "fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (fcntl(p2c[0], F_SETFD, 0) < 0 || fcntl(c2p[1], F_SETFD, 0) < 0)
            _exit(127);
        char input_fd[16], output_fd[16];
        snprintf(input_fd, sizeof(input_fd), "%d", p2c[0]);
        snprintf(output_fd, sizeof(output_fd), "%d", c2p[1]);
        char busnumbuf[16], devnumbuf[16];
        snprintf(busnumbuf, sizeof(busnumbuf), "%u", busnum);
        snprintf(devnumbuf, sizeof(devnumbuf), "%u", devnum);
        char *argv[] = { helper, "--serve", "--profile", (char *)profile,
                         "--busid", (char *)(busid && *busid ? busid : "1-1"),
                         "--busnum", busnumbuf, "--devnum", devnumbuf,
                         "--port", "0", "--ipc-in", input_fd, "--ipc-out", output_fd, NULL };
        execv(helper, argv);
        _exit(127);
    }
    close(p2c[0]);
    close(c2p[1]);
    int ipc_w = p2c[1];
    int ipc_r = c2p[0];
    int flags = fcntl(ipc_r, F_GETFL, 0);
    if (flags >= 0) fcntl(ipc_r, F_SETFL, flags | O_NONBLOCK);
    flags = fcntl(ipc_w, F_GETFL, 0);
    if (flags >= 0) fcntl(ipc_w, F_SETFL, flags | O_NONBLOCK);

    struct t2k_usbip_msg_hdr h;
    if (read_exact_timeout(ipc_r, &h, sizeof(h), 4000) != 0) {
        if (err) snprintf(err, errlen, "USBIP helper did not become ready");
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(ipc_w); close(ipc_r);
        return -1;
    }
    if (h.length > 256) {
        if (err) snprintf(err, errlen, "USBIP helper sent oversized message");
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(ipc_w); close(ipc_r);
        return -1;
    }
    uint8_t payload[256];
    if (read_exact_timeout(ipc_r, payload, h.length, 2000) != 0) {
        if (err) snprintf(err, errlen, "USBIP helper reply truncated");
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(ipc_w); close(ipc_r);
        return -1;
    }
    if (h.type == T2K_USBIP_MSG_ERROR) {
        struct t2k_usbip_error_msg *em = (struct t2k_usbip_error_msg *)payload;
        if (err) snprintf(err, errlen, "USBIP helper error: %.*s",
                          (int)(h.length < sizeof(em->text) ? h.length : sizeof(em->text)), em->text);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(ipc_w); close(ipc_r);
        return -1;
    }
    if (h.type != T2K_USBIP_MSG_READY || h.length != sizeof(struct t2k_usbip_ready_msg)) {
        if (err) snprintf(err, errlen, "USBIP helper unexpected ready message");
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(ipc_w); close(ipc_r);
        return -1;
    }
    struct t2k_usbip_ready_msg ready;
    memcpy(&ready, payload, sizeof(ready));
    int vhci_port = -1;
    bool loaded_vhci = false, loaded_core = false;
    char aerr[256] = "";
    if (t2k_usbip_attach((int)ready.port, busid, &vhci_port,
                         &loaded_vhci, &loaded_core, aerr, sizeof(aerr)) != 0) {
        if (err) snprintf(err, errlen, "USBIP attach failed: %s", aerr);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(ipc_w); close(ipc_r);
        return -1;
    }
    if (out_pid) *out_pid = pid;
    if (out_w) *out_w = ipc_w; else close(ipc_w);
    if (out_r) *out_r = ipc_r; else close(ipc_r);
    if (out_vhci_port) *out_vhci_port = vhci_port;
    if (out_loaded_vhci) *out_loaded_vhci = loaded_vhci;
    if (out_loaded_core) *out_loaded_core = loaded_core;
    T2K_INFO("usbip: %s helper pid=%d tcp_port=%u attached vhci_port=%d",
             ready.profile, (int)pid, ready.port, vhci_port);
    return 0;
}

void t2k_usbip_stop(pid_t *pid, int *ipc_w, int *ipc_r, int *vhci_port)
{
    if (ipc_w && *ipc_w >= 0) {
        close(*ipc_w);
        *ipc_w = -1;
    }
    if (pid && *pid > 0) {
        bool exited = false;
        uint64_t deadline = t2k_mono_ms() + 400;
        while (t2k_mono_ms() < deadline) {
            pid_t r = waitpid(*pid, NULL, WNOHANG);
            if (r == *pid) { exited = true; break; }
            usleep(10000);
        }
        if (!exited) {
            kill(*pid, SIGTERM);
            deadline = t2k_mono_ms() + 700;
            while (t2k_mono_ms() < deadline) {
                pid_t r = waitpid(*pid, NULL, WNOHANG);
                if (r == *pid) { exited = true; break; }
                usleep(10000);
            }
        }
        if (!exited) {
            kill(*pid, SIGKILL);
            waitpid(*pid, NULL, 0);
        }
        *pid = -1;
    }
    if (vhci_port && *vhci_port >= 0) {
        char derr[256] = "";
        if (t2k_usbip_detach(*vhci_port, derr, sizeof(derr)) != 0)
            T2K_WARN("usbip: detach vhci_port=%d: %s", *vhci_port, derr);
        *vhci_port = -1;
    }
    if (ipc_r && *ipc_r >= 0) {
        close(*ipc_r);
        *ipc_r = -1;
    }
}

int t2k_usbip_unload(bool vhci, bool core, char *err, size_t errlen)
{
    if (!vhci && !core) return 0;
    if (g_usbip_broker_fd >= 0) {
        char req[64], reply[1024];
        snprintf(req, sizeof(req), "UNLOAD %d %d", vhci ? 1 : 0, core ? 1 : 0);
        int br = broker_request(req, reply, sizeof(reply));
        if (br == 0) return 0;
        if (br == 1) {
            if (err && errlen) snprintf(err, errlen, "%s", reply[0] ? reply : "USBIP module unload failed");
            return -1;
        }
    }
    char helper[512];
    if (!t2k_usbip_find_helper(helper, sizeof(helper))) {
        if (err) snprintf(err, errlen, "USBIP helper not found");
        return -1;
    }
    char hp[4096], pkexec[512];
    const char *hpath = absolute_helper_path(helper, hp, sizeof(hp));
    bool escalate = usbip_use_pkexec(hpath, pkexec, sizeof(pkexec));
    char *argv[8];
    int n = 0;
    if (escalate) argv[n++] = pkexec;
    argv[n++] = (char *)hpath;
    argv[n++] = (char *)"--unload";
    if (vhci) argv[n++] = (char *)"--vhci";
    if (core) argv[n++] = (char *)"--core";
    argv[n] = NULL;
    char text[1024] = "";
    int rc = run_capture(argv, text, sizeof(text), escalate ? 120000 : 6000);
    if (rc != 0 && err && errlen) {
        char *nl = strchr(text, '\n');
        if (nl) *nl = '\0';
        snprintf(err, errlen, "%s", text[0] ? text : "USBIP module unload failed");
    }
    return rc == 0 ? 0 : -1;
}

int t2k_usbip_send_state(int ipc_w, const struct t2k_usbip_state *state)
{
    if (ipc_w < 0 || !state) return -1;
    uint8_t buf[sizeof(struct t2k_usbip_msg_hdr) + sizeof(struct t2k_usbip_state)];
    struct t2k_usbip_msg_hdr h;
    h.type = T2K_USBIP_MSG_STATE;
    h.length = sizeof(struct t2k_usbip_state);
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), state, sizeof(*state));
    ssize_t n = write(ipc_w, buf, sizeof(buf));
    if (n == (ssize_t)sizeof(buf)) return 0;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return -1;
}

int t2k_usbip_read_msgs(struct t2k_usbip_reader *rd, int ipc_r,
                        t2k_usbip_msg_cb cb, void *ud)
{
    if (!rd || ipc_r < 0) return 0;
    bool processed = false;
    for (;;) {
        if (rd->len < sizeof(rd->buf)) {
            ssize_t n = read(ipc_r, rd->buf + rd->len, sizeof(rd->buf) - rd->len);
            if (n > 0) {
                rd->len += (size_t)n;
            } else if (n == 0) {
                return -1;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                return -1;
            }
        }
        if (rd->len < sizeof(struct t2k_usbip_msg_hdr)) break;
        struct t2k_usbip_msg_hdr h;
        memcpy(&h, rd->buf, sizeof(h));
        if (h.length > sizeof(rd->buf) - sizeof(h)) {
            rd->len = 0;
            return -1;
        }
        size_t total = sizeof(h) + h.length;
        if (rd->len < total) break;
        if (cb) cb(ud, h.type, rd->buf + sizeof(h), h.length);
        processed = true;
        memmove(rd->buf, rd->buf + total, rd->len - total);
        rd->len -= total;
    }
    return processed ? 1 : 0;
}
