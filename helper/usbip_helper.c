/* touch2key USBIP helper: USBIP device server + narrow privileged attach/detach.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "usbip_proto.h"
#include "usbip_profiles.h"
#include "usbip_server.h"
#include "usbip_device.h"
#include "tcpip_server.h"
#include "usbip_protocol_definitions.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <grp.h>
#include <linux/usb/ch9.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <ctype.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop;
static int g_ipc_out = 4;

static void stop_handler(int sig)
{
    (void)sig;
    g_stop = 1;
    tcpip_server_stop();
}

static uint64_t broker_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static bool write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
            return false;
        }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool send_msg(uint32_t type, const void *payload, uint32_t len)
{
    uint8_t buf[sizeof(struct t2k_usbip_msg_hdr) + 160];
    if (len > sizeof(buf) - sizeof(struct t2k_usbip_msg_hdr)) return false;
    struct t2k_usbip_msg_hdr h;
    h.type = type;
    h.length = len;
    memcpy(buf, &h, sizeof(h));
    if (len) memcpy(buf + sizeof(h), payload, len);
    return write_all(g_ipc_out, buf, sizeof(h) + len);
}

static void on_rumble(void *ud, uint8_t left, uint8_t right)
{
    (void)ud;
    struct t2k_usbip_rumble_msg m;
    memset(&m, 0, sizeof(m));
    m.left = left;
    m.right = right;
    m.valid = 1;
    send_msg(T2K_USBIP_MSG_RUMBLE, &m, sizeof(m));
}

static bool find_vhci_sysfs(char *out, size_t outlen)
{
    glob_t g;
    memset(&g, 0, sizeof(g));
    int rc = glob("/sys/devices/platform/vhci_hcd*/attach", 0, NULL, &g);
    bool found = false;
    if (rc == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            char dir[512];
            snprintf(dir, sizeof(dir), "%s", g.gl_pathv[i]);
            char *slash = strrchr(dir, '/');
            if (!slash) continue;
            *slash = '\0';
            char detach[600];
            snprintf(detach, sizeof(detach), "%s/detach", dir);
            if (access(detach, F_OK) == 0) {
                snprintf(out, outlen, "%s", dir);
                found = true;
                break;
            }
        }
    }
    globfree(&g);
    return found;
}

static int count_free_ports(const char *sysfs)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/status", sysfs);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    int free_ports = 0;
    while (fgets(line, sizeof(line), f)) {
        char hub[16];
        int port = 0;
        unsigned int sta = 0;
        if (sscanf(line, "%15s %d %x", hub, &port, &sta) == 3) {
            if (sta == 4) free_ports++;
        }
    }
    fclose(f);
    return free_ports;
}

static int port_is_free(const char *sysfs, int want_port, bool *found)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/status", sysfs);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    int freev = -1;
    *found = false;
    while (fgets(line, sizeof(line), f)) {
        char hub[16];
        int port = 0;
        unsigned int sta = 0;
        if (sscanf(line, "%15s %d %x", hub, &port, &sta) == 3 && port == want_port) {
            *found = true;
            freev = (sta == 4) ? 1 : 0;
            break;
        }
    }
    fclose(f);
    return freev;
}

static int find_free_port(const char *sysfs, bool super, int *out_port)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/status", sysfs);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    int found = -1;
    while (fgets(line, sizeof(line), f)) {
        char hub[16];
        int port = 0;
        unsigned int sta = 0;
        if (sscanf(line, "%15s %d %x", hub, &port, &sta) != 3) continue;
        bool is_ss = strncmp(hub, "ss", 2) == 0;
        if (sta == 4 && is_ss == super) {
            found = port;
            break;
        }
    }
    fclose(f);
    if (found < 0) return -1;
    *out_port = found;
    return 0;
}

static int sysfs_write(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t len = strlen(text);
    ssize_t n = write(fd, text, len);
    int saved = errno;
    close(fd);
    errno = saved;
    return (n == (ssize_t)len) ? 0 : -1;
}

static bool module_loaded(const char *name)
{
    char path[256];
    snprintf(path, sizeof(path), "/sys/module/%s", name);
    struct stat st;
    return stat(path, &st) == 0;
}

static bool find_module_file_one(const char *stem, char *out, size_t outlen)
{
    struct utsname u;
    if (uname(&u) != 0) return false;
    char patterns[8][512];
    int np = 0;
    snprintf(patterns[np++], sizeof(patterns[0]),
             "/lib/modules/%s/kernel/drivers/usb/usbip/%s.ko*", u.release, stem);
    snprintf(patterns[np++], sizeof(patterns[0]),
             "/usr/lib/modules/%s/kernel/drivers/usb/usbip/%s.ko*", u.release, stem);
    snprintf(patterns[np++], sizeof(patterns[0]),
             "/lib/modules/%s/updates/%s.ko*", u.release, stem);
    snprintf(patterns[np++], sizeof(patterns[0]),
             "/lib/modules/%s/extra/%s.ko*", u.release, stem);
    for (int i = 0; i < np; i++) {
        glob_t g;
        memset(&g, 0, sizeof(g));
        if (glob(patterns[i], 0, NULL, &g) == 0 && g.gl_pathc > 0) {
            snprintf(out, outlen, "%s", g.gl_pathv[0]);
            globfree(&g);
            return true;
        }
        globfree(&g);
    }
    return false;
}

static bool find_module_file(const char *hyphen_name, const char *under_name,
                             char *out, size_t outlen)
{
    if (find_module_file_one(hyphen_name, out, outlen)) return true;
    return find_module_file_one(under_name, out, outlen);
}

static int run_root_command(const char *path, char *const argv[], int timeout_ms)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execv(path, argv);
        _exit(127);
    }
    int st = 0;
    for (int i = 0; i < timeout_ms / 20; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
        if (r < 0) return -1;
        usleep(20000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return -1;
}

static bool ensure_vhci_loaded(char *sysfs, size_t sysfs_len)
{
    if (find_vhci_sysfs(sysfs, sysfs_len)) return true;
    char vhci_path[512] = "", core_path[512] = "";
    bool vhci_file = find_module_file("vhci-hcd", "vhci_hcd", vhci_path, sizeof(vhci_path));
    bool core_file = find_module_file("usbip-core", "usbip_core", core_path, sizeof(core_path));
    (void)core_file;
    if (!vhci_file) return false;
    /* The helper is only privileged for this narrow operation. */
    char *probe_argv[] = { (char *)"modprobe", (char *)"vhci_hcd", NULL };
    const char *modprobe_paths[] = { "/usr/sbin/modprobe", "/sbin/modprobe", "/usr/bin/modprobe" };
    int rc = -1;
    for (size_t i = 0; i < sizeof(modprobe_paths) / sizeof(modprobe_paths[0]); i++) {
        if (access(modprobe_paths[i], X_OK) == 0) {
            rc = run_root_command(modprobe_paths[i], probe_argv, 4000);
            if (rc == 0) break;
        }
    }
    if (rc != 0 && core_file && access("/usr/sbin/insmod", X_OK) == 0) {
        char *ins_core[] = { (char *)"insmod", core_path, NULL };
        char *ins_vhci[] = { (char *)"insmod", vhci_path, NULL };
        if (!module_loaded("usbip_core"))
            run_root_command("/usr/sbin/insmod", ins_core, 2000);
        run_root_command("/usr/sbin/insmod", ins_vhci, 2000);
    }
    for (int i = 0; i < 150; i++) {
        if (find_vhci_sysfs(sysfs, sysfs_len)) return true;
        usleep(20000);
    }
    return false;
}

static int cmd_probe(void)
{
    char sysfs[512];
    bool have = find_vhci_sysfs(sysfs, sizeof(sysfs));
    bool vhci_loaded = module_loaded("vhci_hcd") || have;
    bool core_loaded = module_loaded("usbip_core");
    char vhci_path[512] = "", core_path[512] = "";
    bool vhci_file = find_module_file("vhci-hcd", "vhci_hcd", vhci_path, sizeof(vhci_path));
    bool core_file = find_module_file("usbip-core", "usbip_core", core_path, sizeof(core_path));
    int free_ports = have ? count_free_ports(sysfs) : -1;
    char attach[600], detach[600];
    snprintf(attach, sizeof(attach), "%s/attach", sysfs);
    snprintf(detach, sizeof(detach), "%s/detach", sysfs);
    bool priv = have && (geteuid() == 0 ||
                         (access(attach, W_OK) == 0 && access(detach, W_OK) == 0));
    if (!have && geteuid() == 0) priv = true;
    printf("usbip.vhci=%d\n", have ? 1 : 0);
    printf("usbip.vhci_loaded=%d\n", vhci_loaded ? 1 : 0);
    printf("usbip.vhci_module_file=%d\n", vhci_file ? 1 : 0);
    printf("usbip.usbip_core_loaded=%d\n", core_loaded ? 1 : 0);
    printf("usbip.usbip_core_module_file=%d\n", core_file ? 1 : 0);
    printf("usbip.sysfs=%s\n", have ? sysfs : "");
    printf("usbip.privileged=%d\n", priv ? 1 : 0);
    printf("usbip.free_ports=%d\n", free_ports);
    fflush(stdout);
    return (have || vhci_file) ? 0 : 1;
}

static int tcp_connect(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

static int cmd_attach(int port, const char *busid)
{
    char sysfs[512];
    bool had_vhci = find_vhci_sysfs(sysfs, sizeof(sysfs)) || module_loaded("vhci_hcd");
    bool had_core = module_loaded("usbip_core");
    if (!ensure_vhci_loaded(sysfs, sizeof(sysfs))) {
        fprintf(stderr, "attach: vhci_hcd unavailable (module not loaded and no loadable .ko)\n");
        return 2;
    }
    bool loaded_vhci = !had_vhci && (module_loaded("vhci_hcd") || find_vhci_sysfs(sysfs, sizeof(sysfs)));
    bool loaded_core = !had_core && module_loaded("usbip_core");
    char attach_path[600], detach_path[600];
    snprintf(attach_path, sizeof(attach_path), "%s/attach", sysfs);
    snprintf(detach_path, sizeof(detach_path), "%s/detach", sysfs);
    if (geteuid() != 0 && (access(attach_path, W_OK) != 0 || access(detach_path, W_OK) != 0)) {
        fprintf(stderr, "attach: insufficient privilege for %s\n", attach_path);
        return 3;
    }
    int fd = tcp_connect(port);
    if (fd < 0) {
        fprintf(stderr, "attach: cannot connect to USBIP server on 127.0.0.1:%d: %s\n",
                port, strerror(errno));
        return 4;
    }
    op_req_head_t req;
    memset(&req, 0, sizeof(req));
    req.version = htons(0x0111);
    req.command_code = htons(OP_REQ_IMPORT);
    char busid_buf[32];
    memset(busid_buf, 0, sizeof(busid_buf));
    snprintf(busid_buf, sizeof(busid_buf), "%s", busid && *busid ? busid : "1-1");
    if (!write_all(fd, &req, sizeof(req)) || !write_all(fd, busid_buf, sizeof(busid_buf))) {
        fprintf(stderr, "attach: import request write failed: %s\n", strerror(errno));
        close(fd);
        return 4;
    }
    op_rep_head_t rep;
    if (!read_all(fd, &rep, sizeof(rep))) {
        fprintf(stderr, "attach: import reply read failed\n");
        close(fd);
        return 4;
    }
    uint16_t code = ntohs(rep.reply_code);
    uint32_t status = ntohl(rep.status);
    if (code != OP_REP_IMPORT || status != 0) {
        fprintf(stderr, "attach: import refused (reply=0x%04x status=%u)\n", code, status);
        close(fd);
        return 4;
    }
    usbip_device_id_t did;
    usbip_device_descriptor_t ddesc;
    if (!read_all(fd, &did, sizeof(did)) || !read_all(fd, &ddesc, sizeof(ddesc))) {
        fprintf(stderr, "attach: incomplete import reply\n");
        close(fd);
        return 4;
    }
    uint32_t busnum = ntohl(did.busnum);
    uint32_t devnum = ntohl(did.devnum);
    uint32_t speed = ntohl(did.speed);
    uint32_t devid = (busnum << 16) | devnum;
    bool super = speed >= USB_SPEED_SUPER;
    int last_port = -1;
    int rc = -1;
    for (int attempt = 0; attempt < 50; attempt++) {
        int free_port = -1;
        if (find_free_port(sysfs, super, &free_port) < 0) {
            usleep(20000);
            continue;
        }
        last_port = free_port;
        char text[96];
        snprintf(text, sizeof(text), "%d %d %u %u", free_port, fd, devid, speed);
        if (sysfs_write(attach_path, text) == 0) {
            rc = 0;
            printf("ATTACHED vhci_port=%d devid=%u speed=%u loaded_vhci=%d loaded_core=%d\n",
                   free_port, devid, speed, loaded_vhci ? 1 : 0, loaded_core ? 1 : 0);
            fflush(stdout);
            break;
        }
        if (errno == EACCES || errno == EPERM) {
            fprintf(stderr, "attach: sysfs write denied: %s\n", strerror(errno));
            break;
        }
        usleep(20000);
    }
    if (rc != 0 && last_port >= 0)
        fprintf(stderr, "attach: failed to attach device to vhci port %d: %s\n",
                last_port, strerror(errno));
    close(fd);
    return rc == 0 ? 0 : 5;
}

static int cmd_detach(int port)
{
    char sysfs[512];
    if (!find_vhci_sysfs(sysfs, sizeof(sysfs))) {
        fprintf(stderr, "detach: vhci_hcd sysfs not found\n");
        return 2;
    }
    char detach_path[600];
    snprintf(detach_path, sizeof(detach_path), "%s/detach", sysfs);
    if (geteuid() != 0 && access(detach_path, W_OK) != 0) {
        fprintf(stderr, "detach: insufficient privilege for %s\n", detach_path);
        return 3;
    }
    bool found = false;
    int st = port_is_free(sysfs, port, &found);
    if (!found || st == 1) {
        printf("DETACHED vhci_port=%d\n", port);
        fflush(stdout);
        return 0;
    }
    char text[32];
    snprintf(text, sizeof(text), "%d", port);
    if (sysfs_write(detach_path, text) != 0) {
        fprintf(stderr, "detach: write failed: %s\n", strerror(errno));
        return 4;
    }
    for (int i = 0; i < 100; i++) {
        int cur = port_is_free(sysfs, port, &found);
        if (!found || cur == 1) break;
        usleep(10000);
    }
    printf("DETACHED vhci_port=%d\n", port);
    fflush(stdout);
    return 0;
}

static int remove_module(const char *name)
{
    if (!module_loaded(name)) return 0;
    char *argv[] = { (char *)"modprobe", (char *)"-r", (char *)name, NULL };
    const char *paths[] = { "/usr/sbin/modprobe", "/sbin/modprobe", "/usr/bin/modprobe" };
    for (int attempt = 0; attempt < 8; attempt++) {
        for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
            if (access(paths[i], X_OK) == 0) {
                run_root_command(paths[i], argv, 3000);
                break;
            }
        }
        if (!module_loaded(name)) return 0;
        usleep(150000);
    }
    return -1;
}

static int cmd_unload(bool vhci, bool core)
{
    if (geteuid() != 0) {
        fprintf(stderr, "unload: insufficient privilege\n");
        return 3;
    }
    int rc = 0;
    if (vhci && remove_module("vhci_hcd") != 0) rc = 1;
    if (core && rc == 0 && remove_module("usbip_core") != 0) rc = 1;
    printf("UNLOADED vhci=%d core=%d rc=%d\n",
           module_loaded("vhci_hcd") ? 0 : 1,
           module_loaded("usbip_core") ? 0 : 1, rc);
    fflush(stdout);
    return rc;
}

static void drop_setuid_if_needed(void)
{
    uid_t ruid = getuid();
    gid_t rgid = getgid();
    if (geteuid() == 0 && ruid != 0) {
        setgroups(0, NULL);
        if (setresgid(rgid, rgid, rgid) != 0 || setresuid(ruid, ruid, ruid) != 0) {
            fprintf(stderr, "serve: cannot drop privileges: %s\n", strerror(errno));
            _exit(1);
        }
    }
}

static int cmd_serve(int argc, char **argv)
{
    const char *profile = NULL;
    const char *busid = "1-1";
    uint32_t busnum = 2, devnum = 3;
    int port = 0;
    int ipc_in = 3;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) profile = argv[++i];
        else if (strcmp(argv[i], "--busid") == 0 && i + 1 < argc) busid = argv[++i];
        else if (strcmp(argv[i], "--busnum") == 0 && i + 1 < argc) busnum = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--devnum") == 0 && i + 1 < argc) devnum = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--ipc-in") == 0 && i + 1 < argc) ipc_in = atoi(argv[++i]);
        else if (strcmp(argv[i], "--ipc-out") == 0 && i + 1 < argc) g_ipc_out = atoi(argv[++i]);
    }
    if (!profile) {
        fprintf(stderr, "serve: --profile is required\n");
        return 2;
    }
    drop_setuid_if_needed();

    char err[256] = "";
    struct t2k_usbip_dev *dev = t2k_usbip_dev_create(profile, busid, busnum, devnum, err, sizeof(err));
    if (!dev) {
        struct t2k_usbip_error_msg em;
        memset(&em, 0, sizeof(em));
        snprintf(em.text, sizeof(em.text), "%s", err);
        send_msg(T2K_USBIP_MSG_ERROR, &em, sizeof(em));
        fprintf(stderr, "serve: %s\n", err);
        return 1;
    }
    t2k_usbip_dev_set_rumble_cb(dev, on_rumble, NULL);

    int flags = fcntl(g_ipc_out, F_GETFL, 0);
    if (flags >= 0) fcntl(g_ipc_out, F_SETFL, flags | O_NONBLOCK);

    char portbuf[16];
    snprintf(portbuf, sizeof(portbuf), "%d", port);
    setenv("USBIP_PORT", portbuf, 1);

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = stop_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    if (!usbip_server_start(t2k_usbip_dev_device(dev))) {
        struct t2k_usbip_error_msg em;
        memset(&em, 0, sizeof(em));
        snprintf(em.text, sizeof(em.text), "usbip_server_start failed");
        send_msg(T2K_USBIP_MSG_ERROR, &em, sizeof(em));
        t2k_usbip_dev_destroy(dev);
        return 1;
    }

    struct t2k_usbip_ready_msg ready;
    memset(&ready, 0, sizeof(ready));
    ready.port = (uint32_t)usbip_server_get_port();
    ready.busnum = busnum;
    ready.devnum = devnum;
    ready.speed = USB_SPEED_FULL;
    ready.pid = (uint32_t)getpid();
    snprintf(ready.profile, sizeof(ready.profile), "%s", t2k_usbip_profile_canonical(profile));
    if (!send_msg(T2K_USBIP_MSG_READY, &ready, sizeof(ready))) {
        usbip_server_stop();
        t2k_usbip_dev_destroy(dev);
        return 1;
    }

    int ipc_flags = fcntl(ipc_in, F_GETFL, 0);
    if (ipc_flags >= 0) fcntl(ipc_in, F_SETFL, ipc_flags | O_NONBLOCK);

    while (!g_stop) {
        struct pollfd pfd;
        pfd.fd = ipc_in;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 2);
        if (pr > 0) {
            if (pfd.revents & POLLIN) {
                for (;;) {
                    struct t2k_usbip_msg_hdr h;
                    ssize_t n = read(ipc_in, &h, sizeof(h));
                    if (n == 0) { g_stop = 1; break; }
                    if (n < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if ((size_t)n != sizeof(h)) break;
                    uint8_t payload[256];
                    uint32_t rem = h.length;
                    if (rem > sizeof(payload)) {
                        rem = sizeof(payload);
                        /* Drain unknown large message not supported. */
                    }
                    size_t got = 0;
                    while (got < rem) {
                        ssize_t r = read(ipc_in, payload + got, rem - got);
                        if (r > 0) { got += (size_t)r; continue; }
                        if (r < 0 && errno == EINTR) continue;
                        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                            struct pollfd wp = { .fd = ipc_in, .events = POLLIN };
                            if (poll(&wp, 1, 10) > 0) continue;
                        }
                        g_stop = 1;
                        break;
                    }
                    if (g_stop) break;
                    if (h.type == T2K_USBIP_MSG_STATE && rem == sizeof(struct t2k_usbip_state)) {
                        struct t2k_usbip_state st;
                        memcpy(&st, payload, sizeof(st));
                        t2k_usbip_dev_update_state(dev, &st);
                    }
                }
            } else if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                break;
            }
        }
        t2k_usbip_dev_tick(dev);
    }

    usbip_server_stop();
    t2k_usbip_dev_destroy(dev);
    return 0;
}

/* ---------------------------------------------------------------------------
 * One-shot privileged broker: started once via pkexec, then serves narrow
 * attach/detach/unload requests over the caller's private Unix socket so
 * switching controllers never prompts for authentication again.
 * ------------------------------------------------------------------------- */
static int broker_self_capture(char *const extra[], char *out, size_t outlen,
                               int timeout_ms)
{
    if (out && outlen) out[0] = '\0';
    char exe[4096];
    ssize_t el = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (el <= 0) return -1;
    exe[el] = '\0';
    char *argv[16];
    size_t n = 0;
    argv[n++] = exe;
    for (size_t i = 0; extra && extra[i]; i++) {
        if (n + 1 >= sizeof(argv) / sizeof(argv[0])) return -1;
        argv[n++] = extra[i];
    }
    argv[n] = NULL;

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return -1;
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
        execv(exe, argv);
        _exit(127);
    }
    close(pfd[1]);
    uint64_t deadline = broker_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 8000);
    size_t used = 0;
    bool eof = false;
    while (!eof) {
        int rem = (int)(deadline > broker_now_ms() ? deadline - broker_now_ms() : 0);
        if (rem <= 0) break;
        struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
        int pr = poll(&pf, 1, rem);
        if (pr <= 0) break;
        char tmp[256];
        ssize_t r = read(pfd[0], tmp, sizeof(tmp));
        if (r > 0) {
            if (used + (size_t)r + 1 < outlen) {
                memcpy(out + used, tmp, (size_t)r);
                used += (size_t)r;
                out[used] = '\0';
            }
        } else if (r == 0) {
            eof = true;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);
    int st = 0;
    uint64_t wait_deadline = broker_now_ms() + 1500;
    for (;;) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) break;
        if (r < 0) { st = -1; break; }
        if (broker_now_ms() >= wait_deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            break;
        }
        usleep(10000);
    }
    for (size_t i = 0; i < used; i++) {
        if (out[i] == '\n' || out[i] == '\r' || out[i] == '\t') out[i] = ' ';
    }
    while (used > 0 && out[used - 1] == ' ') out[--used] = '\0';
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return -1;
}

static bool broker_valid_busid(const char *s)
{
    if (!s || !*s || strlen(s) >= 32) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (!isalnum(*p) && *p != '-' && *p != '_' && *p != '.') return false;
    }
    return true;
}

static int cmd_broker(int argc, char **argv)
{
    const char *sockpath = NULL;
    const char *token = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) sockpath = argv[++i];
        else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) token = argv[++i];
        else {
            fprintf(stderr, "broker: unknown argument '%s'\n", argv[i]);
            return 2;
        }
    }
    if (!sockpath || !token || strlen(token) < 16) {
        fprintf(stderr, "broker: --socket and --token are required\n");
        return 2;
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(sockpath) >= sizeof(sa.sun_path)) {
        fprintf(stderr, "broker: socket path too long\n");
        return 2;
    }
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sockpath);

    signal(SIGPIPE, SIG_IGN);
    int fd = -1;
    for (int attempt = 0; attempt < 100; attempt++) {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return 1;
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) break;
        close(fd);
        fd = -1;
        usleep(20000);
    }
    if (fd < 0) {
        fprintf(stderr, "broker: cannot connect to %s\n", sockpath);
        return 1;
    }
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);

    char hello[96];
    snprintf(hello, sizeof(hello), "HELLO %s\n", token);
    if (!write_all(fd, hello, strlen(hello))) {
        close(fd);
        return 1;
    }

    char line[512];
    while (true) {
        size_t used = 0;
        bool eof = false;
        while (used + 1 < sizeof(line)) {
            struct pollfd pf = { .fd = fd, .events = POLLIN };
            int pr = poll(&pf, 1, 500);
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0) continue;
            char ch;
            ssize_t r = read(fd, &ch, 1);
            if (r == 0) { eof = true; break; }
            if (r < 0) {
                if (errno == EINTR) continue;
                eof = true;
                break;
            }
            if (ch == '\n') break;
            if (ch != '\r') line[used++] = ch;
        }
        line[used] = '\0';
        if (eof && used == 0) break;
        if (used == 0) continue;

        char reply[640];
        int rc = -1;
        int handled = 0;
        int port = 0, vhci = 0, core = 0;
        char busid[64];
        if (sscanf(line, "ATTACH %d %63s", &port, busid) == 2 &&
            port > 0 && port <= 65535 && broker_valid_busid(busid)) {
            char portbuf[16];
            snprintf(portbuf, sizeof(portbuf), "%d", port);
            char *args[] = { (char *)"--attach", (char *)"--port", portbuf,
                             (char *)"--busid", busid, NULL };
            char out[512] = "";
            rc = broker_self_capture(args, out, sizeof(out), 20000);
            snprintf(reply, sizeof(reply), "%s %s\n", rc == 0 ? "OK" : "ERR",
                     out[0] ? out : (rc == 0 ? "ATTACHED" : "USBIP attach failed"));
            handled = 1;
        } else if (sscanf(line, "DETACH %d", &port) == 1 &&
                   port >= 0 && port < 65536) {
            char portbuf[16];
            snprintf(portbuf, sizeof(portbuf), "%d", port);
            char *args[] = { (char *)"--detach", portbuf, NULL };
            char out[512] = "";
            rc = broker_self_capture(args, out, sizeof(out), 8000);
            snprintf(reply, sizeof(reply), "%s %s\n", rc == 0 ? "OK" : "ERR",
                     out[0] ? out : (rc == 0 ? "DETACHED" : "USBIP detach failed"));
            handled = 1;
        } else if (sscanf(line, "UNLOAD %d %d", &vhci, &core) == 2 &&
                   (vhci == 0 || vhci == 1) && (core == 0 || core == 1)) {
            char *args[6];
            size_t n = 0;
            args[n++] = (char *)"--unload";
            if (vhci) args[n++] = (char *)"--vhci";
            if (core) args[n++] = (char *)"--core";
            args[n] = NULL;
            char out[512] = "";
            rc = broker_self_capture(args, out, sizeof(out), 12000);
            snprintf(reply, sizeof(reply), "%s %s\n", rc == 0 ? "OK" : "ERR",
                     out[0] ? out : (rc == 0 ? "UNLOADED" : "USBIP unload failed"));
            handled = 1;
        }
        if (!handled) snprintf(reply, sizeof(reply), "ERR bad request\n");
        if (!write_all(fd, reply, strlen(reply))) break;
    }
    close(fd);
    return 0;
}

static void usage(FILE *out)
{
    fprintf(out,
        "touch2key-usbip-helper\n"
        "  --probe\n"
        "  --attach --port TCP_PORT [--busid 1-1]\n"
        "  --detach VHCI_PORT\n"
        "  --unload [--vhci] [--core]\n"
        "  --broker --socket PATH --token TOKEN\n"
        "  --serve --profile xbox|ps4|ps5|switch [--port 0] [--busid 1-1]\n"
        "          [--busnum 2] [--devnum 3] [--ipc-in 3] [--ipc-out 4]\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage(stderr);
        return 2;
    }
    if (strcmp(argv[1], "--probe") == 0) return cmd_probe();
    if (strcmp(argv[1], "--attach") == 0) {
        int port = 0;
        const char *busid = "1-1";
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
            else if (strcmp(argv[i], "--busid") == 0 && i + 1 < argc) busid = argv[++i];
            else { fprintf(stderr, "attach: unknown/incomplete argument '%s'\n", argv[i]); return 2; }
        }
        if (port <= 0 || port > 65535) {
            fprintf(stderr, "attach: --port is required\n");
            return 2;
        }
        return cmd_attach(port, busid);
    }
    if (strcmp(argv[1], "--detach") == 0) {
        if (argc < 3) {
            fprintf(stderr, "detach: missing VHCI_PORT\n");
            return 2;
        }
        return cmd_detach(atoi(argv[2]));
    }
    if (strcmp(argv[1], "--unload") == 0) {
        bool unload_vhci = false, unload_core = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--vhci") == 0) unload_vhci = true;
            else if (strcmp(argv[i], "--core") == 0) unload_core = true;
            else { fprintf(stderr, "unload: unknown argument '%s'\n", argv[i]); return 2; }
        }
        if (!unload_vhci && !unload_core) {
            unload_vhci = true;
            unload_core = true;
        }
        return cmd_unload(unload_vhci, unload_core);
    }
    if (strcmp(argv[1], "--serve") == 0) return cmd_serve(argc - 2, argv + 2);
    if (strcmp(argv[1], "--broker") == 0) return cmd_broker(argc - 2, argv + 2);
    if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        usage(stdout);
        return 0;
    }
    fprintf(stderr, "touch2key-usbip-helper: unknown command '%s'\n", argv[1]);
    usage(stderr);
    return 2;
}
