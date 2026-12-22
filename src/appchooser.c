/* Pick an XDG desktop application for the nested compositor fallback.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "appchooser.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define APP_MAX 256

struct app_entry {
    char *id;
    char *name;
    char *label;
    char *exec_line;
    char *command;
};

static void set_error(char *err, size_t errlen, const char *fmt, ...)
{
    if (!err || errlen == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static void trim_inplace(char *s)
{
    if (!s) return;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static bool executable_in_path(const char *name)
{
    if (!name || !*name) return false;
    if (strchr(name, '/')) return access(name, X_OK) == 0;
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
            if (access(buf, X_OK) == 0) return true;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

static void free_app_entry(struct app_entry *a)
{
    free(a->id);
    free(a->name);
    free(a->label);
    free(a->exec_line);
    free(a->command);
    memset(a, 0, sizeof(*a));
}

static void free_apps(struct app_entry *apps, int count)
{
    for (int i = 0; i < count; i++) free_app_entry(&apps[i]);
}

static bool app_is_duplicate(const struct app_entry *apps, int count,
                             const char *id)
{
    for (int i = 0; i < count; i++)
        if (apps[i].id && strcmp(apps[i].id, id) == 0) return true;
    return false;
}

static bool parse_desktop_file(const char *path, const char *id,
                               struct app_entry *out)
{
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char *line = NULL;
    size_t cap = 0;
    bool in_main = false, type_app = false, hidden = false, nodisplay = false;
    char *name = NULL, *exec = NULL, *tryexec = NULL;
    while (getline(&line, &cap, f) >= 0) {
        trim_inplace(line);
        if (!line[0] || line[0] == '#') continue;
        if (line[0] == '[') {
            in_main = strcmp(line, "[Desktop Entry]") == 0;
            continue;
        }
        if (!in_main) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_inplace(key);
        trim_inplace(val);
        if (strcmp(key, "Type") == 0) {
            type_app = strcmp(val, "Application") == 0;
        } else if (strcmp(key, "Hidden") == 0) {
            hidden = strcasecmp(val, "true") == 0;
        } else if (strcmp(key, "NoDisplay") == 0) {
            nodisplay = strcasecmp(val, "true") == 0;
        } else if (strcmp(key, "Name") == 0 && !name && *val) {
            name = strdup(val);
        } else if (strcmp(key, "Exec") == 0 && !exec && *val) {
            exec = strdup(val);
        } else if (strcmp(key, "TryExec") == 0 && !tryexec && *val) {
            tryexec = strdup(val);
        }
    }
    free(line);
    fclose(f);
    if (!type_app || hidden || nodisplay || !name || !exec ||
        !*name || !*exec) {
        free(name);
        free(exec);
        free(tryexec);
        return false;
    }
    if (tryexec && *tryexec && !executable_in_path(tryexec)) {
        free(name);
        free(exec);
        free(tryexec);
        return false;
    }
    free(tryexec);
    size_t ll = strlen(name) + strlen(id) + 5;
    char *label = malloc(ll);
    if (!label) {
        free(name);
        free(exec);
        return false;
    }
    snprintf(label, ll, "%s [%s]", name, id);
    out->id = strdup(id);
    out->name = name;
    out->label = label;
    out->exec_line = exec;
    if (!out->id) {
        free_app_entry(out);
        return false;
    }
    return true;
}

static int scan_dir(const char *dir, struct app_entry *apps, int count)
{
    DIR *d = opendir(dir);
    if (!d) return count;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && count < APP_MAX) {
        size_t nl = strlen(de->d_name);
        if (nl <= 8 || strcmp(de->d_name + nl - 8, ".desktop") != 0)
            continue;
        if (app_is_duplicate(apps, count, de->d_name)) continue;
        char path[4600];
        int n = snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(path)) continue;
        if (parse_desktop_file(path, de->d_name, &apps[count])) count++;
    }
    closedir(d);
    return count;
}

static int scan_apps(struct app_entry *apps, int max)
{
    char dirs[16][4096];
    int ndirs = 0;
    const char *home = getenv("HOME");
    const char *data_home = getenv("XDG_DATA_HOME");
    char base[4096];
    if (data_home && *data_home) {
        snprintf(base, sizeof(base), "%s", data_home);
    } else if (home && *home) {
        snprintf(base, sizeof(base), "%s/.local/share", home);
    } else {
        base[0] = '\0';
    }
    if (base[0]) {
        snprintf(dirs[ndirs], sizeof(dirs[ndirs]), "%s/applications", base);
        ndirs++;
    }
    const char *data_dirs = getenv("XDG_DATA_DIRS");
    if (!data_dirs || !*data_dirs) data_dirs = "/usr/local/share:/usr/share";
    char *copy = strdup(data_dirs);
    if (copy) {
        char *save = NULL;
        for (char *p = strtok_r(copy, ":", &save); p && ndirs < 16;
             p = strtok_r(NULL, ":", &save)) {
            if (!*p) continue;
            bool dup = false;
            for (int i = 0; i < ndirs; i++)
                if (strcmp(dirs[i], p) == 0) { dup = true; break; }
            if (dup) continue;
            char full[4096];
            int n = snprintf(full, sizeof(full), "%s/applications", p);
            if (n <= 0 || (size_t)n >= sizeof(full)) continue;
            snprintf(dirs[ndirs], sizeof(dirs[ndirs]), "%s", full);
            ndirs++;
        }
        free(copy);
    }
    int count = 0;
    for (int i = 0; i < ndirs && count < max; i++)
        count = scan_dir(dirs[i], apps, count);
    return count;
}

static int app_sort_cmp(const void *pa, const void *pb)
{
    const struct app_entry *a = pa, *b = pb;
    int c = strcasecmp(a->name ? a->name : "", b->name ? b->name : "");
    if (c) return c;
    return strcmp(a->id ? a->id : "", b->id ? b->id : "");
}

static void append_char(char **buf, size_t *len, size_t *cap, char c)
{
    if (*len + 2 > *cap) {
        size_t nc = *cap ? *cap * 2 : 64;
        char *nb = realloc(*buf, nc);
        if (!nb) return;
        *buf = nb;
        *cap = nc;
    }
    (*buf)[(*len)++] = c;
    (*buf)[*len] = '\0';
}

static void append_text(char **buf, size_t *len, size_t *cap, const char *s)
{
    while (s && *s) append_char(buf, len, cap, *s++);
}

static bool shell_arg_safe(const char *arg)
{
    if (!arg || !*arg) return false;
    for (const unsigned char *p = (const unsigned char *)arg; *p; p++) {
        if (isalnum(*p)) continue;
        if (strchr("_@%+=:,./-", *p)) continue;
        return false;
    }
    return true;
}

static void append_shell_arg(char **buf, size_t *len, size_t *cap,
                             const char *arg)
{
    if (!arg) return;
    if (shell_arg_safe(arg)) {
        append_text(buf, len, cap, arg);
        return;
    }
    append_char(buf, len, cap, '\'');
    for (const char *p = arg; *p; p++) {
        if (*p == '\'') append_text(buf, len, cap, "'\\''");
        else append_char(buf, len, cap, *p);
    }
    append_char(buf, len, cap, '\'');
}

/* Convert a desktop Exec= value into a shell command with desktop field
 * codes removed and each argv element safely quoted. */
static char *desktop_exec_to_command(const char *line)
{
    if (!line || !*line) return NULL;
    char *tokens[128];
    int ntok = 0;
    char tok[2048];
    size_t tl = 0;
    bool in_token = false;
    char quote = 0;
    const char *p = line;
    while (*p) {
        if (quote) {
            if (*p == quote) {
                quote = 0;
                p++;
                continue;
            }
            if (quote == '"' && *p == '\\' && p[1]) {
                p++;
                in_token = true;
                if (tl + 1 < sizeof(tok)) tok[tl++] = *p;
                p++;
                continue;
            }
            if (*p == '%' && p[1] == '%') {
                in_token = true;
                if (tl + 1 < sizeof(tok)) tok[tl++] = '%';
                p += 2;
                continue;
            }
            if (*p == '%' && p[1] && strchr("fFuUdDnNickvm", p[1])) {
                p += 2;
                continue;
            }
            in_token = true;
            if (tl + 1 < sizeof(tok)) tok[tl++] = *p;
            p++;
            continue;
        }
        if (isspace((unsigned char)*p)) {
            if (in_token || tl > 0) {
                if (ntok < 128) {
                    tok[tl] = '\0';
                    tokens[ntok] = strdup(tok);
                    if (tokens[ntok]) ntok++;
                }
                tl = 0;
                in_token = false;
            }
            p++;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            quote = *p++;
            in_token = true;
            continue;
        }
        if (*p == '\\' && p[1]) {
            in_token = true;
            if (tl + 1 < sizeof(tok)) tok[tl++] = p[1];
            p += 2;
            continue;
        }
        if (*p == '%' && p[1] == '%') {
            in_token = true;
            if (tl + 1 < sizeof(tok)) tok[tl++] = '%';
            p += 2;
            continue;
        }
        if (*p == '%' && p[1] && strchr("fFuUdDnNickvm", p[1])) {
            p += 2;
            continue;
        }
        in_token = true;
        if (tl + 1 < sizeof(tok)) tok[tl++] = *p;
        p++;
    }
    if (in_token || tl > 0) {
        if (ntok < 128) {
            tok[tl] = '\0';
            tokens[ntok] = strdup(tok);
            if (tokens[ntok]) ntok++;
        }
    }
    if (ntok == 0) return NULL;
    char *cmd = NULL;
    size_t len = 0, cap = 0;
    for (int i = 0; i < ntok; i++) {
        if (i) append_char(&cmd, &len, &cap, ' ');
        append_shell_arg(&cmd, &len, &cap, tokens[i]);
        free(tokens[i]);
    }
    return cmd;
}

static void write_all_fd(int fd, const char *data, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, data, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        data += n;
        len -= (size_t)n;
    }
}

/* Run a chooser with optional stdin text and capture its stdout. */
static int run_chooser(char *const argv[], const char *input,
                       char *out, size_t outlen)
{
    if (out && outlen) out[0] = '\0';
    int outp[2], inp[2] = {-1, -1};
    if (pipe(outp) < 0) return -1;
    if (input && pipe(inp) < 0) {
        close(outp[0]);
        close(outp[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(outp[0]);
        close(outp[1]);
        if (input) { close(inp[0]); close(inp[1]); }
        return -1;
    }
    if (pid == 0) {
        if (input) {
            dup2(inp[0], STDIN_FILENO);
            close(inp[0]);
            close(inp[1]);
        } else {
            int nullfd = open("/dev/null", O_RDONLY);
            if (nullfd >= 0) {
                dup2(nullfd, STDIN_FILENO);
                close(nullfd);
            }
        }
        dup2(outp[1], STDOUT_FILENO);
        close(outp[0]);
        close(outp[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(outp[1]);
    if (input) {
        close(inp[0]);
        write_all_fd(inp[1], input, strlen(input));
        close(inp[1]);
    }
    size_t used = 0;
    while (out && used + 1 < outlen) {
        ssize_t n = read(outp[0], out + used, outlen - used - 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    if (out && outlen) out[used] = '\0';
    close(outp[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

static char *join_labels(const struct app_entry *apps, int count)
{
    size_t total = 1;
    for (int i = 0; i < count; i++)
        total += strlen(apps[i].label) + 1;
    char *buf = malloc(total);
    if (!buf) return NULL;
    char *p = buf;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(apps[i].label);
        memcpy(p, apps[i].label, n);
        p += n;
        *p++ = '\n';
    }
    *p = '\0';
    return buf;
}

static int find_selected(const struct app_entry *apps, int count,
                         const char *selected, bool by_id)
{
    for (int i = 0; i < count; i++) {
        const char *s = by_id ? apps[i].id : apps[i].label;
        if (s && strcmp(s, selected) == 0) return i;
    }
    return -1;
}

char *t2k_choose_application(char *err, size_t errlen)
{
    if (err && errlen) err[0] = '\0';
    struct app_entry *apps = calloc(APP_MAX, sizeof(*apps));
    if (!apps) {
        set_error(err, errlen, "out of memory");
        return NULL;
    }
    int count = scan_apps(apps, APP_MAX);
    if (count <= 0) {
        free(apps);
        set_error(err, errlen, "No desktop applications found; specify an executable with --launch");
        return NULL;
    }
    qsort(apps, (size_t)count, sizeof(*apps), app_sort_cmp);

    char output[2048] = "";
    int rc = -1;
    bool by_id = false;
    if (executable_in_path("zenity")) {
        char **argv = calloc((size_t)count + 16, sizeof(char *));
        int n = 0;
        argv[n++] = (char *)"zenity";
        argv[n++] = (char *)"--list";
        argv[n++] = (char *)"--title=Touch2Key";
        argv[n++] = (char *)"--column=Application";
        argv[n++] = (char *)"--hide-header";
        argv[n++] = (char *)"--width=520";
        argv[n++] = (char *)"--height=600";
        for (int i = 0; i < count; i++) argv[n++] = apps[i].label;
        argv[n] = NULL;
        rc = run_chooser(argv, NULL, output, sizeof(output));
        free(argv);
    } else if (executable_in_path("yad")) {
        char **argv = calloc((size_t)count + 16, sizeof(char *));
        int n = 0;
        argv[n++] = (char *)"yad";
        argv[n++] = (char *)"--list";
        argv[n++] = (char *)"--title=Touch2Key";
        argv[n++] = (char *)"--column=Application";
        argv[n++] = (char *)"--hide-header";
        argv[n++] = (char *)"--width=520";
        argv[n++] = (char *)"--height=600";
        for (int i = 0; i < count; i++) argv[n++] = apps[i].label;
        argv[n] = NULL;
        rc = run_chooser(argv, NULL, output, sizeof(output));
        free(argv);
    } else if (executable_in_path("kdialog")) {
        char **argv = calloc((size_t)count * 2 + 12, sizeof(char *));
        int n = 0;
        argv[n++] = (char *)"kdialog";
        argv[n++] = (char *)"--title";
        argv[n++] = (char *)"Touch2Key";
        argv[n++] = (char *)"--menu";
        argv[n++] = (char *)"Select application";
        for (int i = 0; i < count; i++) {
            argv[n++] = apps[i].id;
            argv[n++] = apps[i].label;
        }
        argv[n] = NULL;
        rc = run_chooser(argv, NULL, output, sizeof(output));
        free(argv);
        by_id = true;
    } else {
        const char *tool = NULL;
        char *argv_rofi[] = {(char *)"rofi", (char *)"-dmenu", (char *)"-i",
                             (char *)"-p", (char *)"Touch2Key", NULL};
        char *argv_wofi[] = {(char *)"wofi", (char *)"--dmenu",
                             (char *)"--prompt", (char *)"Touch2Key", NULL};
        char *argv_fuzzel[] = {(char *)"fuzzel", (char *)"--dmenu",
                               (char *)"--prompt", (char *)"Touch2Key", NULL};
        char **argv = NULL;
        if (executable_in_path("rofi")) { tool = "rofi"; argv = argv_rofi; }
        else if (executable_in_path("wofi")) { tool = "wofi"; argv = argv_wofi; }
        else if (executable_in_path("fuzzel")) { tool = "fuzzel"; argv = argv_fuzzel; }
        if (tool) {
            char *input = join_labels(apps, count);
            if (!input) {
                set_error(err, errlen, "out of memory");
            } else {
                rc = run_chooser(argv, input, output, sizeof(output));
                free(input);
            }
        }
    }
    if (rc < 0) {
        free_apps(apps, count);
        free(apps);
        if (!(err && errlen && err[0]))
            set_error(err, errlen,
                      "No application chooser found; specify an executable with --launch");
        return NULL;
    }
    if (rc != 0) {
        free_apps(apps, count);
        free(apps);
        set_error(err, errlen, "application selection cancelled");
        return NULL;
    }
    trim_inplace(output);
    if (!output[0]) {
        free_apps(apps, count);
        free(apps);
        set_error(err, errlen, "application selection cancelled");
        return NULL;
    }
    int idx = find_selected(apps, count, output, by_id);
    if (idx < 0) {
        free_apps(apps, count);
        free(apps);
        set_error(err, errlen, "selected application could not be resolved");
        return NULL;
    }
    char *command = desktop_exec_to_command(apps[idx].exec_line);
    if (!command) {
        set_error(err, errlen, "selected application has no usable Exec line");
    }
    free_apps(apps, count);
    free(apps);
    return command;
}
