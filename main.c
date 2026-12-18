#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <json-c/json.h>
#include <systemd/sd-bus.h>

#define SVC  "org.fcitx.Fcitx5"
#define PATH "/controller"
#define IFACE "org.fcitx.Fcitx.Controller1"
#define MAX_WINS 256
#define MAX_KEYS 1024
#define MAX_FORCE 64
#define KEY_LEN 256
#define RESTORE_DELAY_MS 0
#define IGNORE_AFTER_APPLY_MS 350

static int debug_enabled = 0;
static char active_im[128] = "rime";
static char en_im[128] = "keyboard-us";
static char config_file[PATH_MAX];
static int force_apply = 0;

typedef struct {
    char target[KEY_LEN];
    char state[128];
} ForceRule;
static ForceRule force_rules[MAX_FORCE];
static int nforce = 0;

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) end--;
    *end = 0;
    return s;
}

static void init_config_path(void) {
    const char *cf = getenv("FCITX5_CONTEXT_STATE_CONFIG");
    if (cf && cf[0]) {
        snprintf(config_file, sizeof(config_file), "%s", cf);
        return;
    }
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        snprintf(config_file, sizeof(config_file), "%s/fcitx5-context-state/config", xdg);
    } else {
        const char *home = getenv("HOME");
        if (!home) home = "/tmp";
        snprintf(config_file, sizeof(config_file), "%s/.config/fcitx5-context-state/config", home);
    }
}

/* Pick the default non-English input method from fcitx5's profile. */
static int detect_active_im(const char *en, char *out, size_t outsz) {
    char profile[PATH_MAX];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) snprintf(profile, sizeof(profile), "%s/fcitx5/profile", xdg);
    else {
        const char *home = getenv("HOME");
        if (!home) home = "/tmp";
        snprintf(profile, sizeof(profile), "%s/.config/fcitx5/profile", home);
    }
    FILE *f = fopen(profile, "r");
    if (!f) return -1;
    char def_im[128] = "";
    char first_im[128] = "";
    int in_group0 = 0, in_item0 = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *p = trim_ws(line);
        if (!*p || *p == '#') continue;
        if (*p == '[') {
            in_group0 = strcmp(p, "[Groups/0]") == 0;
            in_item0 = strncmp(p, "[Groups/0/Items/", 16) == 0;
            continue;
        }
        if (!in_group0 && !in_item0) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim_ws(p);
        char *v = trim_ws(eq + 1);
        if (!*v) continue;
        if (in_group0 && strcmp(k, "DefaultIM") == 0) {
            snprintf(def_im, sizeof(def_im), "%s", v);
        } else if (in_item0 && strcmp(k, "Name") == 0 && !first_im[0]) {
            if (strcmp(v, en) != 0 && strncmp(v, "keyboard-", 9) != 0)
                snprintf(first_im, sizeof(first_im), "%s", v);
        }
    }
    fclose(f);
    if (def_im[0] && strcmp(def_im, en) != 0 && strncmp(def_im, "keyboard-", 9) != 0) {
        snprintf(out, outsz, "%s", def_im);
        return 0;
    }
    if (first_im[0]) {
        snprintf(out, outsz, "%s", first_im);
        return 0;
    }
    return -1;
}

static int force_rules_equal(const ForceRule *a, int na, const ForceRule *b, int nb) {
    if (na != nb) return 0;
    for (int i = 0; i < na; i++) {
        if (strcmp(a[i].target, b[i].target) != 0 || strcmp(a[i].state, b[i].state) != 0)
            return 0;
    }
    return 1;
}

/* Configuration file (key=value):
 *   active_im=rime        (legacy alias: zh_im; any non-English IME e.g. mozc)
 *   en_im=keyboard-us
 *   force_im.<app-id-or-context>=<state>   (lock a context to en/active/<IME>)
 * If active_im is omitted, auto-detect from fcitx5 profile. Returns 1 if changed. */
static int reload_config(void) {
    char new_active[sizeof(active_im)] = "";
    char new_en[sizeof(en_im)] = "keyboard-us";
    ForceRule new_rules[MAX_FORCE];
    int new_nforce = 0;
    FILE *f = fopen(config_file, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = 0;
            char *p = trim_ws(line);
            if (!*p || *p == '#') continue;
            char *eq = strchr(p, '=');
            if (!eq) continue;
            *eq = 0;
            char *k = trim_ws(p);
            char *v = trim_ws(eq + 1);
            if (!*v) continue;
            if (strcmp(k, "active_im") == 0 || strcmp(k, "active-im") == 0 ||
                strcmp(k, "zh_im") == 0 || strcmp(k, "zh-im") == 0) {
                snprintf(new_active, sizeof(new_active), "%s", v);
            } else if (strcmp(k, "en_im") == 0 || strcmp(k, "en-im") == 0) {
                snprintf(new_en, sizeof(new_en), "%s", v);
            } else if ((strncmp(k, "force_im.", 9) == 0 || strncmp(k, "force-im.", 9) == 0) && k[9]) {
                if (new_nforce < MAX_FORCE) {
                    snprintf(new_rules[new_nforce].target, sizeof(new_rules[new_nforce].target), "%s", k + 9);
                    snprintf(new_rules[new_nforce].state, sizeof(new_rules[new_nforce].state), "%s", v);
                    new_nforce++;
                }
            }
        }
        fclose(f);
    }
    if (!new_active[0]) {
        if (detect_active_im(new_en, new_active, sizeof(new_active)) != 0)
            snprintf(new_active, sizeof(new_active), "rime");
    }
    if (strcmp(new_active, active_im) == 0 && strcmp(new_en, en_im) == 0 &&
        force_rules_equal(force_rules, nforce, new_rules, new_nforce))
        return 0;
    snprintf(active_im, sizeof(active_im), "%s", new_active);
    snprintf(en_im, sizeof(en_im), "%s", new_en);
    memcpy(force_rules, new_rules, sizeof(new_rules[0]) * (size_t)new_nforce);
    nforce = new_nforce;
    return 1;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void dbg(const char *fmt, ...) {
    if (!debug_enabled) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[fcitx5-context-state] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

typedef struct {
    long long id;
    char app_id[256];
    long pid;
} Win;

static Win wins[MAX_WINS];
static int nwins = 0;
static long long focused_id = -1;

static Win *win_find(long long id) {
    for (int i = 0; i < nwins; i++) if (wins[i].id == id) return &wins[i];
    return NULL;
}

static void win_update_from_json(json_object *w) {
    if (!w || !json_object_is_type(w, json_type_object)) return;
    json_object *v = NULL;
    long long id = -1;
    if (json_object_object_get_ex(w, "id", &v)) id = json_object_get_int64(v);
    if (id < 0) return;
    Win *slot = win_find(id);
    if (!slot) {
        if (nwins >= MAX_WINS) return;
        slot = &wins[nwins++];
        memset(slot, 0, sizeof(*slot));
        slot->id = id;
    }
    slot->app_id[0] = 0;
    if (json_object_object_get_ex(w, "app_id", &v) && v && json_object_is_type(v, json_type_string))
        snprintf(slot->app_id, sizeof(slot->app_id), "%s", json_object_get_string(v));
    slot->pid = 0;
    if (json_object_object_get_ex(w, "pid", &v) && v && json_object_is_type(v, json_type_int))
        slot->pid = json_object_get_int(v);
}

static void win_remove(long long id) {
    for (int i = 0; i < nwins; i++) {
        if (wins[i].id == id) {
            wins[i] = wins[nwins - 1];
            nwins--;
            return;
        }
    }
}

typedef struct {
    char key[KEY_LEN];
    char state[128]; /* "en", "active" (= active_im), or a concrete IME name */
} KeyState;

static KeyState persist[MAX_KEYS];
static int npersist = 0;
static KeyState memory_keys[MAX_KEYS];
static int nmem = 0;
static char state_file[PATH_MAX];

static int map_get(KeyState *m, int n, const char *key, char *out, size_t outsz) {
    for (int i = 0; i < n; i++) {
        if (strcmp(m[i].key, key) == 0) {
            snprintf(out, outsz, "%s", m[i].state);
            return 1;
        }
    }
    return 0;
}

static int map_set(KeyState *m, int *pn, const char *key, const char *state) {
    for (int i = 0; i < *pn; i++) {
        if (strcmp(m[i].key, key) == 0) {
            if (strcmp(m[i].state, state) == 0) return 0;
            snprintf(m[i].state, sizeof(m[i].state), "%s", state);
            return 1;
        }
    }
    if (*pn >= MAX_KEYS) return 0;
    snprintf(m[*pn].key, KEY_LEN, "%s", key);
    snprintf(m[*pn].state, sizeof(m[*pn].state), "%s", state);
    (*pn)++;
    return 1;
}

static int is_rime_im(const char *im) {
    return im && strcmp(im, "rime") == 0;
}

/* Concrete fcitx5 current effective state -> canonical state value.
 * Rime's internal ascii_mode is represented as "<im>+en" (e.g. rime+en). */
static void canonical_state(const char *cur_im, char *out, size_t outsz) {
    if (strcmp(cur_im, en_im) == 0) snprintf(out, outsz, "en");
    else if (strcmp(cur_im, active_im) == 0) snprintf(out, outsz, "active");
    else snprintf(out, outsz, "%s", cur_im);
}

/* Canonical state value -> concrete fcitx5 input method name and ascii flag. */
static void resolve_state_ex(const char *state, char *out, size_t outsz, int *ascii_out) {
    if (ascii_out) *ascii_out = 0;
    char base[128];
    size_t slen = strlen(state);
    if (slen > 3 && strcmp(state + slen - 3, "+en") == 0) {
        size_t blen = slen - 3;
        if (blen >= sizeof(base)) blen = sizeof(base) - 1;
        memcpy(base, state, blen);
        base[blen] = 0;
        if (ascii_out) *ascii_out = 1;
    } else {
        snprintf(base, sizeof(base), "%s", state);
    }
    if (strcmp(base, "en") == 0) snprintf(out, outsz, "%s", en_im);
    else if (strcmp(base, "active") == 0) snprintf(out, outsz, "%s", active_im);
    else snprintf(out, outsz, "%s", base);
}

static void effective_from_target(const char *im, int ascii, char *out, size_t outsz) {
    if (ascii && is_rime_im(im)) snprintf(out, outsz, "%s+en", im);
    else snprintf(out, outsz, "%s", im);
}

static void resolve_state(const char *state, char *out, size_t outsz) {
    int ascii = 0;
    resolve_state_ex(state, out, outsz, &ascii);
}

static void purge_mem_window(long long id) {
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "win:%lld:", id);
    size_t plen = strlen(prefix);
    int out = 0;
    for (int i = 0; i < nmem; i++) {
        if (strncmp(memory_keys[i].key, prefix, plen) == 0) continue;
        if (out != i) memory_keys[out] = memory_keys[i];
        out++;
    }
    nmem = out;
}

static void mkdirs_for_file(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (!slash) return;
    *slash = 0;
    char cmd[PATH_MAX * 2];
    /* directories are only under user's state dir; simple mkdir -p */
    snprintf(cmd, sizeof(cmd), "mkdir -p -- '%s' && chmod 700 -- '%s' 2>/dev/null", tmp, tmp);
    int rc = system(cmd);
    (void)rc;
}

static void load_state(void) {
    FILE *f = fopen(state_file, "r");
    if (!f) return;
    json_object *root = json_object_from_file(state_file);
    fclose(f);
    if (!root) return;
    json_object *ctx = NULL;
    if (json_object_object_get_ex(root, "contexts", &ctx) && ctx && json_object_is_type(ctx, json_type_object)) {
        json_object_object_foreach(ctx, k, v) {
            char st[128] = "en";
            if (json_object_is_type(v, json_type_string)) {
                const char *s = json_object_get_string(v);
                if (strcmp(s, "zh") == 0 || strcmp(s, "active") == 0) {
                    snprintf(st, sizeof(st), "active");
                } else if (strcmp(s, "en") == 0) {
                    snprintf(st, sizeof(st), "en");
                } else if (strcmp(s, "rime") == 0 && strcmp(active_im, "rime") == 0) {
                    snprintf(st, sizeof(st), "active");
                } else if (s[0]) {
                    snprintf(st, sizeof(st), "%s", s);
                }
            } else if (json_object_is_type(v, json_type_boolean)) {
                snprintf(st, sizeof(st), "%s", json_object_get_boolean(v) ? "active" : "en");
            }
            map_set(persist, &npersist, k, st);
        }
    }
    json_object_put(root);
}

static void save_state(void) {
    json_object *root = json_object_new_object();
    json_object *ctx = json_object_new_object();
    json_object_object_add(root, "version", json_object_new_int(2));
    for (int i = 0; i < npersist; i++)
        json_object_object_add(ctx, persist[i].key, json_object_new_string(persist[i].state));
    json_object_object_add(root, "contexts", ctx);
    const char *data = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PRETTY);
    if (!data) { json_object_put(root); return; }
    char tmp[PATH_MAX + 32];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", state_file, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        size_t len = strlen(data);
        size_t off = 0;
        while (off < len) {
            ssize_t n = write(fd, data + off, len - off);
            if (n <= 0) break;
            off += (size_t)n;
        }
        fsync(fd);
        close(fd);
        rename(tmp, state_file);
    }
    json_object_put(root);
}

/* ---------- fcitx5 D-Bus ---------- */
static sd_bus *bus = NULL;

static void bus_close(void) {
    if (bus) { sd_bus_flush_close_unref(bus); bus = NULL; }
}
static int bus_ensure(void) {
    if (bus) return 0;
    int r = sd_bus_open_user(&bus);
    if (r < 0) { bus = NULL; return -1; }
    return 0;
}

/* Call fcitx5 without D-Bus auto-start: killing fcitx5 must keep it stopped
 * until the user actually starts it again. */
static int bus_call(const char *member, sd_bus_error *err, sd_bus_message **reply,
                    const char *types, ...) {
    sd_bus_message *m = NULL;
    int r = sd_bus_message_new_method_call(bus, &m, SVC, PATH, IFACE, member);
    if (r < 0) return r;
    sd_bus_message_set_auto_start(m, 0);
    if (types) {
        va_list ap;
        va_start(ap, types);
        r = sd_bus_message_appendv(m, types, ap);
        va_end(ap);
        if (r < 0) { sd_bus_message_unref(m); return r; }
    }
    r = sd_bus_call(bus, m, 0, err, reply);
    sd_bus_message_unref(m);
    return r;
}

static int dbus_state(int *st) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (bus_ensure() < 0) return -1;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *m = NULL;
        int r = bus_call("State", &err, &m, NULL);
        if (r >= 0) {
            int32_t v = 0;
            r = sd_bus_message_read(m, "i", &v);
            sd_bus_message_unref(m);
            sd_bus_error_free(&err);
            if (r >= 0) { *st = v; return 0; }
        } else {
            sd_bus_error_free(&err);
            sd_bus_message_unref(m);
        }
        bus_close();
    }
    return -1;
}

static int dbus_im(char *out, size_t outsz) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (bus_ensure() < 0) return -1;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *m = NULL;
        int r = bus_call("CurrentInputMethod", &err, &m, NULL);
        if (r >= 0) {
            const char *s = NULL;
            r = sd_bus_message_read(m, "s", &s);
            if (r >= 0 && s) snprintf(out, outsz, "%s", s);
            sd_bus_message_unref(m);
            sd_bus_error_free(&err);
            if (r >= 0 && s) return 0;
        } else {
            sd_bus_error_free(&err);
            sd_bus_message_unref(m);
        }
        bus_close();
    }
    return -1;
}

static int dbus_set_im(const char *im) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (bus_ensure() < 0) return -1;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        int r = bus_call("SetCurrentIM", &err, NULL, "s", im);
        sd_bus_error_free(&err);
        if (r >= 0) return 0;
        bus_close();
    }
    return -1;
}

static int rime_call(const char *member, sd_bus_error *err,
                     sd_bus_message **reply, const char *types, ...) {
    sd_bus_message *m = NULL;
    int r = sd_bus_message_new_method_call(bus, &m, SVC, "/rime",
                                           "org.fcitx.Fcitx.Rime1", member);
    if (r < 0) return r;
    sd_bus_message_set_auto_start(m, 0);
    if (types) {
        va_list ap;
        va_start(ap, types);
        r = sd_bus_message_appendv(m, types, ap);
        va_end(ap);
        if (r < 0) { sd_bus_message_unref(m); return r; }
    }
    r = sd_bus_call(bus, m, 0, err, reply);
    sd_bus_message_unref(m);
    return r;
}

static int rime_is_ascii(int *out) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (bus_ensure() < 0) return -1;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *m = NULL;
        int r = rime_call("IsAsciiMode", &err, &m, NULL);
        if (r >= 0 && m) {
            int b = 0;
            r = sd_bus_message_read(m, "b", &b);
            sd_bus_message_unref(m);
            sd_bus_error_free(&err);
            if (r >= 0) { *out = b ? 1 : 0; return 0; }
        } else {
            if (m) sd_bus_message_unref(m);
            sd_bus_error_free(&err);
        }
        bus_close();
    }
    return -1;
}

static int rime_set_ascii(int ascii) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (bus_ensure() < 0) return -1;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        int r = rime_call("SetAsciiMode", &err, NULL, "b", ascii ? 1 : 0);
        sd_bus_error_free(&err);
        if (r >= 0) return 0;
        bus_close();
    }
    return -1;
}

static int dbus_noarg(const char *member) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (bus_ensure() < 0) return -1;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        int r = bus_call(member, &err, NULL, NULL);
        sd_bus_error_free(&err);
        if (r >= 0) return 0;
        bus_close();
    }
    return -1;
}

/* Return the UUID of the currently focused fcitx5 input context, or "" if none.
 * A newly focused app/text field creates a new IC with its own default state,
 * which must not be mistaken for the user toggling the input method. */
static int fcitx_focused_ic(char *out, size_t outsz) {
    out[0] = 0;
    if (bus_ensure() < 0) return -1;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = bus_call("DebugInfo", &err, &reply, NULL);
    if (r < 0) {
        sd_bus_error_free(&err);
        if (reply) sd_bus_message_unref(reply);
        bus_close();
        return -1;
    }
    const char *s = NULL;
    if (sd_bus_message_read(reply, "s", &s) >= 0 && s) {
        const char *p = s;
        while ((p = strstr(p, "focus:1")) != NULL) {
            if (p[7] != 0 && !isspace((unsigned char)p[7])) { p += 7; continue; }
            const char *lb = p;
            while (lb > s && lb[-1] != '\n') lb--;
            const char *open = memchr(lb, '[', (size_t)(p - lb));
            const char *close = open ? memchr(open + 1, ']', (size_t)(p - open - 1)) : NULL;
            if (open && close && close > open + 1) {
                size_t len = (size_t)(close - open - 1);
                if (len >= outsz) len = outsz - 1;
                memcpy(out, open + 1, len);
                out[len] = 0;
                break;
            }
            p += 7;
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return 0;
}

/* Track the fcitx5 D-Bus unique name so a quick restart (D-Bus activated) is not
 * mistaken for the user toggling the input method state. */
static char fcitx_owner[128] = "";
static int fcitx_owner_changed(void) {
    if (bus_ensure() < 0) return -1;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, "org.freedesktop.DBus",
                               "/org/freedesktop/DBus", "org.freedesktop.DBus",
                               "GetNameOwner", &err, &reply, "s", SVC);
    const char *cur = "";
    if (r >= 0 && reply) {
        const char *owner = NULL;
        if (sd_bus_message_read(reply, "s", &owner) >= 0 && owner)
            cur = owner;
    }
    if (reply) sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    int changed = 0;
    if (fcitx_owner[0] == 0) {
        snprintf(fcitx_owner, sizeof(fcitx_owner), "%s", cur);
    } else if (strcmp(fcitx_owner, cur) != 0) {
        snprintf(fcitx_owner, sizeof(fcitx_owner), "%s", cur);
        changed = 1;
    }
    return changed;
}

/* Current effective state: active IME name (with Rime +en suffix if its ascii
 * mode is on) when activated, otherwise en_im. */
static int fcitx_current_im(char *out, size_t outsz) {
    int st = 0;
    char im[128] = "";
    if (dbus_state(&st) < 0) return -1;
    if (dbus_im(im, sizeof(im)) < 0) return -1;
    if (st == 2 && im[0] && strcmp(im, en_im) != 0) {
        if (is_rime_im(im)) {
            int ascii = 0;
            if (rime_is_ascii(&ascii) == 0 && ascii) {
                snprintf(out, outsz, "%s+en", im);
                return 0;
            }
        }
        snprintf(out, outsz, "%s", im);
    } else {
        snprintf(out, outsz, "%s", en_im);
    }
    return 0;
}

static int fcitx_apply_state(const char *state) {
    char target[128];
    int want_ascii = 0;
    resolve_state_ex(state, target, sizeof(target), &want_ascii);
    int target_en = strcmp(target, en_im) == 0;
    if (target_en) {
        dbus_set_im(en_im);
        int st = 0;
        if (dbus_state(&st) == 0 && st == 2) dbus_noarg("Deactivate");
    } else {
        dbus_set_im(target);
        int st = 0;
        if (dbus_state(&st) == 0 && st != 2) dbus_noarg("Activate");
        if (is_rime_im(target)) rime_set_ascii(want_ascii);
    }
    char expected[128];
    effective_from_target(target, want_ascii, expected, sizeof(expected));
    char cur[128] = "";
    if (fcitx_current_im(cur, sizeof(cur)) != 0) return -1;
    return strcmp(cur, expected) == 0 ? 0 : -1;
}

/* ---------- niri IPC ---------- */
static char niri_socket[PATH_MAX];

static int niri_find_socket(void) {
    const char *env = getenv("NIRI_SOCKET");
    if (env && env[0] && access(env, F_OK) == 0) {
        snprintf(niri_socket, sizeof(niri_socket), "%s", env);
        return 0;
    }
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt) rt = "/run/user/1000";
    glob_t g;
    memset(&g, 0, sizeof(g));
    char pat[PATH_MAX];
    snprintf(pat, sizeof(pat), "%s/niri.wayland-*.sock", rt);
    if (glob(pat, 0, NULL, &g) == 0 && g.gl_pathc > 0) {
        snprintf(niri_socket, sizeof(niri_socket), "%s", g.gl_pathv[g.gl_pathc - 1]);
        globfree(&g);
        return 0;
    }
    globfree(&g);
    return -1;
}

static int unix_connect_path(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) { close(fd); return -1; }
    strcpy(sa.sun_path, path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(fd); return -1; }
    return fd;
}

static int niri_request(const char *req, char **reply_line) {
    int fd = unix_connect_path(niri_socket);
    if (fd < 0) return -1;
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    char line[64];
    snprintf(line, sizeof(line), "\"%s\"\n", req);
    if (write(fd, line, strlen(line)) < 0) { close(fd); return -1; }
    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);
    if (!buf) { close(fd); return -1; }
    for (;;) {
        if (len + 4096 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); close(fd); return -1; }
            buf = nb;
        }
        ssize_t n = read(fd, buf + len, cap - len - 1);
        if (n <= 0) break;
        len += (size_t)n;
        if (memchr(buf, '\n', len)) break;
    }
    close(fd);
    if (len == 0) { free(buf); return -1; }
    char *nl = memchr(buf, '\n', len);
    if (nl) *nl = 0; else buf[len] = 0;
    *reply_line = buf;
    return 0;
}

static void populate_windows_from_array(json_object *arr) {
    if (!arr || !json_object_is_type(arr, json_type_array)) return;
    nwins = 0;
    focused_id = -1;
    size_t n = json_object_array_length(arr);
    for (size_t i = 0; i < n; i++) {
        json_object *w = json_object_array_get_idx(arr, i);
        win_update_from_json(w);
        json_object *v = NULL;
        if (json_object_object_get_ex(w, "is_focused", &v) && json_object_get_boolean(v)) {
            json_object *idv = NULL;
            if (json_object_object_get_ex(w, "id", &idv)) focused_id = json_object_get_int64(idv);
        }
    }
}

static int niri_initial_windows(void) {
    char *line = NULL;
    if (niri_request("Windows", &line) < 0) return -1;
    json_object *root = json_tokener_parse(line);
    free(line);
    if (!root) return -1;
    int rc = -1;
    json_object *ok = NULL, *winsv = NULL;
    if (json_object_object_get_ex(root, "Ok", &ok) &&
        json_object_object_get_ex(ok, "Windows", &winsv)) {
        populate_windows_from_array(winsv);
        rc = 0;
    }
    json_object_put(root);
    return rc;
}

/* Find a keyboard-focused layer-shell overlay (launcher, panel, menu, etc.).
 * Returns 0 and stores its namespace if one is present. */
static int niri_focused_overlay(char *out, size_t outsz) {
    char *line = NULL;
    if (niri_request("Layers", &line) < 0) return -1;
    json_object *root = json_tokener_parse(line);
    free(line);
    if (!root) return -1;
    int rc = -1;
    json_object *ok = NULL, *layers = NULL;
    if (json_object_object_get_ex(root, "Ok", &ok) &&
        json_object_object_get_ex(ok, "Layers", &layers) &&
        json_object_is_type(layers, json_type_array)) {
        size_t n = json_object_array_length(layers);
        for (size_t i = 0; i < n; i++) {
            json_object *l = json_object_array_get_idx(layers, i);
            json_object *ki = NULL, *ns = NULL;
            if (!json_object_object_get_ex(l, "keyboard_interactivity", &ki) ||
                !ki || !json_object_is_type(ki, json_type_string)) continue;
            if (strcmp(json_object_get_string(ki), "Exclusive") != 0) continue;
            if (!json_object_object_get_ex(l, "namespace", &ns) ||
                !ns || !json_object_is_type(ns, json_type_string)) continue;
            const char *name = json_object_get_string(ns);
            if (!name || !name[0]) continue;
            snprintf(out, outsz, "%s", name);
            rc = 0;
        }
    }
    json_object_put(root);
    return rc;
}

/* ---------- /proc (only walk the focused terminal's descendants) ---------- */
typedef struct {
    int pid, ppid, pgrp, tpgid;
    long tty_nr;
    char comm[64];
} Proc;

static int read_proc_stat(int pid, Proc *p) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    char *lp = strchr(buf, '(');
    char *rp = strrchr(buf, ')');
    if (!lp || !rp || rp <= lp) return -1;
    memset(p, 0, sizeof(*p));
    p->pid = pid;
    size_t clen = (size_t)(rp - lp - 1);
    if (clen >= sizeof(p->comm)) clen = sizeof(p->comm) - 1;
    memcpy(p->comm, lp + 1, clen);
    p->comm[clen] = 0;
    char state = 0;
    int session = 0;
    if (sscanf(rp + 2, "%c %d %d %d %ld %d", &state, &p->ppid, &p->pgrp, &session, &p->tty_nr, &p->tpgid) < 6)
        return -1;
    return 0;
}

static int proc_comm_name(int pid, char *out, size_t outsz) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/comm", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char buf[128];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    char *nl = strpbrk(buf, "\r\n");
    if (nl) *nl = 0;
    snprintf(out, outsz, "%s", buf);
    return 0;
}

static int proc_exe_name(int pid, char *out, size_t outsz) {
    char link[64];
    snprintf(link, sizeof(link), "/proc/%d/exe", pid);
    char target[PATH_MAX];
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n > 0) {
        target[n] = 0;
        char *base = strrchr(target, '/');
        snprintf(out, outsz, "%s", base ? base + 1 : target);
        return 0;
    }
    return proc_comm_name(pid, out, outsz);
}

static int collect_children(int parent, int *out, int max_out) {
    int count = 0;
    char tdir[64];
    snprintf(tdir, sizeof(tdir), "/proc/%d/task", parent);
    DIR *d = opendir(tdir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && count < max_out) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char cpath[128];
        snprintf(cpath, sizeof(cpath), "/proc/%d/task/%s/children", parent, de->d_name);
        FILE *f = fopen(cpath, "r");
        if (!f) continue;
        int c;
        while (count < max_out && fscanf(f, "%d", &c) == 1) out[count++] = c;
        fclose(f);
    }
    closedir(d);
    return count;
}

static int find_fg_process(int winpid, char *comm_out, size_t commsz, char *exe_out, size_t exesz) {
    Proc list[256];
    int n = 0;
    int queue[256];
    int qh = 0, qt = 0;
    if (qt < 256) queue[qt++] = winpid;
    while (qh < qt && n < 256) {
        int parent = queue[qh++];
        int kids[64];
        int nk = collect_children(parent, kids, 64);
        for (int i = 0; i < nk && qt < 256 && n < 256; i++) {
            int c = kids[i];
            bool dup = false;
            for (int k = 0; k < qt; k++) if (queue[k] == c) { dup = true; break; }
            if (dup) continue;
            queue[qt++] = c;
            Proc p;
            if (read_proc_stat(c, &p) == 0) list[n++] = p;
        }
    }
    int best = -1;
    for (int i = 0; i < n; i++) {
        if (list[i].tty_nr > 0 && list[i].tpgid > 0 && list[i].pgrp == list[i].tpgid) {
            if (best < 0 || list[i].pgrp == list[i].pid) best = i;
        }
    }
    if (best < 0) {
        for (int i = 0; i < n; i++) {
            if (list[i].tty_nr > 0) { best = i; break; }
        }
    }
    if (best < 0) return -1;
    snprintf(comm_out, commsz, "%s", list[best].comm);
    if (proc_exe_name(list[best].pid, exe_out, exesz) != 0) snprintf(exe_out, exesz, "%s", comm_out);
    return 0;
}

static int in_list(const char *s, const char *const *list) {
    if (!s || !s[0]) return 0;
    for (int i = 0; list[i]; i++) if (strcmp(s, list[i]) == 0) return 1;
    return 0;
}

static const char *const terminal_apps[] = {
    "kitty", "alacritty", "foot", "footclient", "wezterm", "wezterm-gui",
    "ghostty", "konsole", "gnome-terminal-server", "gnome-terminal", "xterm",
    "urxvt", "rxvt", "st", "tilix", "terminology", "contour", "blackbox",
    "ptyxis", "kgx", "sakura", "qterminal", "lxterminal", "xfce4-terminal",
    "mate-terminal", "terminator", "guake", "tilda", "cool-retro-term",
    "hyper", "warp", "io.elementary.terminal", "com.raggesilver.BlackBox", NULL
};

static const char *const shell_apps[] = {
    "sh", "bash", "zsh", "fish", "dash", "ash", "ksh", "mksh", "pdksh",
    "tcsh", "csh", "nush", "nu", "elvish", "ion", "xonsh", "oil", "osh",
    "ysh", "pwsh", "ssh", "mosh", NULL
};

enum ContextKind { CTX_NONE = 0, CTX_SHELL = 1, CTX_PERSIST = 2, CTX_OVERLAY = 3 };

typedef struct {
    char key[KEY_LEN];
    int kind;
    char app_id[256];
    char term[128];
    char fg[128];
    long pid;
} Context;

static int compute_context(long long win_id, Context *out) {
    memset(out, 0, sizeof(*out));
    Win *w = win_find(win_id);
    if (!w) return -1;
    snprintf(out->app_id, sizeof(out->app_id), "%s", w->app_id);
    out->pid = w->pid;
    char wcomm[64] = "";
    if (w->pid > 0) proc_comm_name((int)w->pid, wcomm, sizeof(wcomm));
    char wexe[128] = "";
    if (w->pid > 0 && proc_exe_name((int)w->pid, wexe, sizeof(wexe)) != 0) wexe[0] = 0;
    if (!wexe[0]) snprintf(wexe, sizeof(wexe), "%s", wcomm);
    int is_term = in_list(wexe, terminal_apps) || in_list(wcomm, terminal_apps) ||
                  in_list(w->app_id, terminal_apps);
    if (is_term) {
        char term[128];
        snprintf(term, sizeof(term), "%s", wexe[0] ? wexe : (wcomm[0] ? wcomm : w->app_id));
        char fg_comm[128] = "", fg_exe[128] = "";
        if (w->pid <= 0 || find_fg_process((int)w->pid, fg_comm, sizeof(fg_comm), fg_exe, sizeof(fg_exe)) != 0)
            return -2;
        const char *fg = fg_exe[0] ? fg_exe : fg_comm;
        if (in_list(fg, shell_apps) || in_list(fg_comm, shell_apps)) {
            snprintf(out->term, sizeof(out->term), "%s", term);
            snprintf(out->fg, sizeof(out->fg), "shell");
            snprintf(out->key, sizeof(out->key), "win:%lld:shell", win_id);
            out->kind = CTX_SHELL;
        } else {
            snprintf(out->term, sizeof(out->term), "%s", term);
            snprintf(out->fg, sizeof(out->fg), "%s", fg);
            snprintf(out->key, sizeof(out->key), "term:%s:%s", term, fg);
            out->kind = CTX_PERSIST;
        }
    } else {
        const char *id = w->app_id[0] ? w->app_id : (wexe[0] ? wexe : wcomm);
        snprintf(out->key, sizeof(out->key), "app:%s", id ? id : "unknown");
        out->kind = CTX_PERSIST;
    }
    return 0;
}

/* ---------- daemon state ---------- */
static Context cur_ctx;
static int cur_valid = 0;
static int ctx_ready = 0;
static int fcitx_lost = 0;
static char expected_im[128] = "";
static int64_t ctx_deadline = 0;
static int64_t ignore_until = 0;
static int restore_attempts = 0;
static char expected_ic[80] = "";

static void set_context(const Context *ctx, int64_t now) {
    if (cur_valid && strcmp(cur_ctx.key, ctx->key) == 0 && cur_ctx.kind == ctx->kind) {
        cur_ctx = *ctx;
        return;
    }
    if (cur_valid)
        dbg("context change: %s -> %s (app=%s term=%s fg=%s)", cur_ctx.key, ctx->key, ctx->app_id, ctx->term, ctx->fg);
    else
        dbg("context: %s (app=%s term=%s fg=%s)", ctx->key, ctx->app_id, ctx->term, ctx->fg);
    cur_ctx = *ctx;
    cur_valid = 1;
    ctx_ready = 0;
    restore_attempts = 0;
    ctx_deadline = now + RESTORE_DELAY_MS;
}

static void clear_context(void) {
    cur_valid = 0;
    ctx_ready = 0;
    cur_ctx.key[0] = 0;
}

static void recompute_focused(int64_t now) {
    if (focused_id < 0) return;
    Win *fw = win_find(focused_id);
    if (!fw) {
        dbg("focused window %lld not in map yet (nwins=%d)", focused_id, nwins);
        return;
    }
    Context c;
    int cr = compute_context(focused_id, &c);
    if (cr == 0) set_context(&c, now);
}

static const char *forced_state_for(const Context *ctx) {
    if (!ctx) return NULL;
    for (int i = 0; i < nforce; i++) {
        const char *t = force_rules[i].target;
        if (!*t) continue;
        if ((ctx->key[0] && strcmp(t, ctx->key) == 0) ||
            (ctx->app_id[0] && strcmp(t, ctx->app_id) == 0) ||
            (strncmp(ctx->key, "app:", 4) == 0 && strcmp(t, ctx->key + 4) == 0))
            return force_rules[i].state;
    }
    return NULL;
}

static void make_overlay_context(const char *ns, Context *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->key, sizeof(out->key), "overlay:%s", ns);
    snprintf(out->app_id, sizeof(out->app_id), "%s", ns);
    out->kind = CTX_OVERLAY;
}

static void check_overlay(int64_t now) {
    char ns[256] = "";
    if (niri_focused_overlay(ns, sizeof(ns)) != 0) return;
    Context c;
    make_overlay_context(ns, &c);
    set_context(&c, now);
}

static int restore_context(int64_t now) {
    if (!cur_valid) return 0;
    char desired[128] = "en";
    const char *forced = forced_state_for(&cur_ctx);
    if (forced) {
        snprintf(desired, sizeof(desired), "%s", forced);
    } else if (cur_ctx.kind == CTX_SHELL || cur_ctx.kind == CTX_OVERLAY) {
        if (!map_get(memory_keys, nmem, cur_ctx.key, desired, sizeof(desired))) {
            snprintf(desired, sizeof(desired), "en");
            map_set(memory_keys, &nmem, cur_ctx.key, desired);
        }
    } else {
        if (!map_get(persist, npersist, cur_ctx.key, desired, sizeof(desired)) &&
            !map_get(memory_keys, nmem, cur_ctx.key, desired, sizeof(desired))) {
            char cur[128] = "";
            if (fcitx_current_im(cur, sizeof(cur)) != 0) {
                ctx_deadline = now + 150;
                return 0;
            }
            canonical_state(cur, desired, sizeof(desired));
            map_set(persist, &npersist, cur_ctx.key, desired);
            save_state();
        }
    }
    char cur[128] = "";
    if (fcitx_current_im(cur, sizeof(cur)) != 0) {
        ctx_deadline = now + 150;
        return 0;
    }
    char target[128];
    int target_ascii = 0;
    resolve_state_ex(desired, target, sizeof(target), &target_ascii);
    char target_eff[128];
    effective_from_target(target, target_ascii, target_eff, sizeof(target_eff));
    dbg("restore %s -> %s (im=%s current=%s)", cur_ctx.key, desired, target_eff, cur);
    if (strcmp(cur, target_eff) != 0 || force_apply) {
        fcitx_apply_state(desired);
        force_apply = 0;
    }
    char after[128] = "";
    if (fcitx_current_im(after, sizeof(after)) != 0) {
        ctx_deadline = now + 120;
        return 0;
    }
    if (strcmp(after, target_eff) != 0 && restore_attempts < 4) {
        restore_attempts++;
        ctx_deadline = now + 120;
        return 0;
    }
    if (strcmp(after, target_eff) != 0) {
        dbg("restore failed %s -> %s (current=%s)", cur_ctx.key, target_eff, after);
        snprintf(expected_im, sizeof(expected_im), "%s", after);
    } else {
        snprintf(expected_im, sizeof(expected_im), "%s", target_eff);
    }
    ignore_until = now + IGNORE_AFTER_APPLY_MS;
    ctx_ready = 1;
    fcitx_lost = 0;
    {
        char ic[80] = "";
        if (fcitx_focused_ic(ic, sizeof(ic)) == 0)
            snprintf(expected_ic, sizeof(expected_ic), "%s", ic);
    }
    return 0;
}

static void daemon_tick(int64_t now) {
    static int64_t next_cfg_check = 0;
    if (now >= next_cfg_check) {
        next_cfg_check = now + 500;
        if (reload_config() > 0) {
            dbg("config reloaded: active_im=%s en_im=%s", active_im, en_im);
            if (cur_valid) {
                force_apply = 1;
                ctx_ready = 0;
                restore_attempts = 0;
                ctx_deadline = now;
                restore_context(now);
                return;
            }
        }
    }
    if (!cur_valid) return;
    if (!ctx_ready) {
        if (now >= ctx_deadline) restore_context(now);
        return;
    }
    int oc = fcitx_owner_changed();
    if (oc < 0) {
        fcitx_lost = 1;
        return;
    }
    if (oc > 0) {
        dbg("fcitx5 restarted, restoring %s", cur_ctx.key);
        fcitx_lost = 0;
        ctx_ready = 0;
        restore_attempts = 0;
        ctx_deadline = now;
        restore_context(now);
        return;
    }
    char cur_im[128] = "";
    if (fcitx_current_im(cur_im, sizeof(cur_im)) != 0) {
        fcitx_lost = 1;
        return;
    }
    if (fcitx_lost) {
        fcitx_lost = 0;
        ctx_ready = 0;
        restore_attempts = 0;
        ctx_deadline = now;
        dbg("fcitx5 is back, restoring %s", cur_ctx.key);
        restore_context(now);
        return;
    }
    {
        const char *forced = forced_state_for(&cur_ctx);
        if (forced) {
            char target[128];
            int target_ascii = 0;
            resolve_state_ex(forced, target, sizeof(target), &target_ascii);
            char target_eff[128];
            effective_from_target(target, target_ascii, target_eff, sizeof(target_eff));
            if (strcmp(cur_im, target_eff) != 0) {
                dbg("forced %s -> %s (current=%s), restoring", cur_ctx.key, forced, cur_im);
                ctx_ready = 0;
                restore_attempts = 0;
                ctx_deadline = now;
                restore_context(now);
                return;
            }
        }
    }
    char ic[80] = "";
    int icrc = fcitx_focused_ic(ic, sizeof(ic));
    if (icrc == 0 && strcmp(ic, expected_ic) != 0) {
        dbg("focused IC changed (%s -> %s), current im=%s", expected_ic, ic, cur_im);
        snprintf(expected_ic, sizeof(expected_ic), "%s", ic);
        if (strcmp(cur_im, expected_im) != 0) {
            /* A newly focused app/text field can start with any default IME
             * (e.g. active Chinese on XWayland games): re-apply the saved state. */
            dbg("IC changed and current im differs, restoring %s", cur_ctx.key);
            ctx_ready = 0;
            restore_attempts = 0;
            ctx_deadline = now;
            restore_context(now);
            return;
        }
    }
    if (now <= ignore_until) return;
    if (icrc == 0 && ic[0] == 0) return;
    if (strcmp(cur_im, expected_im) != 0) {
        char st[128];
        canonical_state(cur_im, st, sizeof(st));
        dbg("user toggled %s -> %s (im=%s)", cur_ctx.key, st, cur_im);
        if (cur_ctx.kind == CTX_SHELL || cur_ctx.kind == CTX_OVERLAY)
            map_set(memory_keys, &nmem, cur_ctx.key, st);
        else {
            map_set(persist, &npersist, cur_ctx.key, st);
            save_state();
        }
        snprintf(expected_im, sizeof(expected_im), "%s", cur_im);
    }
}

/* ---------- event stream ---------- */
static void handle_event_line(const char *line, int64_t now) {
    json_object *root = json_tokener_parse(line);
    if (!root) return;
    json_object *v = NULL;
    if (json_object_object_get_ex(root, "WindowsChanged", &v)) {
        json_object *arr = NULL;
        if (json_object_object_get_ex(v, "windows", &arr)) {
            populate_windows_from_array(arr);
            recompute_focused(now);
        }
    } else if (json_object_object_get_ex(root, "WindowOpenedOrChanged", &v)) {
        json_object *w = NULL;
        if (json_object_object_get_ex(v, "window", &w)) {
            long long id = -1;
            json_object *idv = NULL;
            if (json_object_object_get_ex(w, "id", &idv)) id = json_object_get_int64(idv);
            Win *old = win_find(id);
            long oldpid = old ? old->pid : -1;
            char oldapp[256] = "";
            if (old) snprintf(oldapp, sizeof(oldapp), "%s", old->app_id);
            win_update_from_json(w);
            Win *nw = win_find(id);
            json_object *focv = NULL;
            int is_focused = json_object_object_get_ex(w, "is_focused", &focv) &&
                             focv && json_object_is_type(focv, json_type_boolean) &&
                             json_object_get_boolean(focv);
            if (is_focused) {
                if (focused_id != id) dbg("WindowOpenedOrChanged focused window: %lld", id);
                focused_id = id;
                if (nw) recompute_focused(now);
            } else if (id == focused_id && nw &&
                (oldpid != nw->pid || strcmp(oldapp, nw->app_id) != 0)) {
                recompute_focused(now);
            }
        }
    } else if (json_object_object_get_ex(root, "WindowClosed", &v)) {
        json_object *idv = NULL;
        if (json_object_object_get_ex(v, "id", &idv)) {
            long long id = json_object_get_int64(idv);
            win_remove(id);
            purge_mem_window(id);
            if (id == focused_id) {
                focused_id = -1;
                clear_context();
            }
        }
    } else if (json_object_object_get_ex(root, "WindowFocusChanged", &v)) {
        json_object *idv = NULL;
        if (v && json_object_is_type(v, json_type_object) &&
            json_object_object_get_ex(v, "id", &idv) &&
            idv && json_object_is_type(idv, json_type_int)) {
            focused_id = json_object_get_int64(idv);
            recompute_focused(now);
        } else {
            focused_id = -1;
            check_overlay(now);
        }
    }
    json_object_put(root);
}

static int run_daemon(void) {
    if (niri_find_socket() < 0) {
        fprintf(stderr, "fcitx5-context-state: niri socket not found\n");
        return 1;
    }
    init_config_path();
    reload_config();
    const char *sf = getenv("FCITX5_CONTEXT_STATE_FILE");
    if (sf && sf[0]) {
        snprintf(state_file, sizeof(state_file), "%s", sf);
    } else {
        const char *xdg = getenv("XDG_STATE_HOME");
        if (xdg && xdg[0]) snprintf(state_file, sizeof(state_file), "%s/fcitx5-context-state/state.json", xdg);
        else {
            const char *home = getenv("HOME");
            if (!home) home = "/tmp";
            snprintf(state_file, sizeof(state_file), "%s/.local/state/fcitx5-context-state/state.json", home);
        }
    }
    mkdirs_for_file(state_file);
    load_state();

    niri_initial_windows();
    int evfd = unix_connect_path(niri_socket);
    if (evfd < 0) {
        fprintf(stderr, "fcitx5-context-state: connect to niri failed: %s\n", strerror(errno));
        return 1;
    }
    const char *req = "\"EventStream\"\n";
    if (write(evfd, req, strlen(req)) < 0) {
        fprintf(stderr, "fcitx5-context-state: write EventStream failed\n");
        close(evfd);
        return 1;
    }
    fcntl(evfd, F_SETFL, fcntl(evfd, F_GETFL, 0) | O_NONBLOCK);

    dbg("started, focused=%lld state=%s config=%s active_im=%s en_im=%s",
        focused_id, state_file, config_file, active_im, en_im);
    int64_t now = now_ms();
    recompute_focused(now);

    /* reset IC tracking for a fresh daemon instance */
    expected_ic[0] = 0;
    check_overlay(now);
    int64_t next_overlay_check = 0;
    char rbuf[65536];
    size_t rlen = 0;
    for (;;) {
        struct pollfd pfd = { .fd = evfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 100);
        now = now_ms();
        if (pr > 0 && (pfd.revents & POLLIN || pfd.revents & POLLHUP)) {
            for (;;) {
                if (rlen + 4096 >= sizeof(rbuf)) {
                    /* drop an oversized line */
                    rlen = 0;
                }
                ssize_t n = read(evfd, rbuf + rlen, sizeof(rbuf) - rlen - 1);
                if (n > 0) {
                    rlen += (size_t)n;
                    char *start = rbuf;
                    char *nl;
                    while ((nl = memchr(start, '\n', (rbuf + rlen) - start)) != NULL) {
                        *nl = 0;
                        if (nl > start) handle_event_line(start, now);
                        start = nl + 1;
                    }
                    size_t rem = (size_t)((rbuf + rlen) - start);
                    if (rem && start != rbuf) memmove(rbuf, start, rem);
                    rlen = rem;
                    continue;
                }
                if (n == 0) {
                    /* niri went away: exit so systemd restarts */
                    close(evfd);
                    return 1;
                }
                break;
            }
        }
        if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP))) {
            close(evfd);
            return 1;
        }
        if (focused_id >= 0) recompute_focused(now);
        else if (now >= next_overlay_check) {
            next_overlay_check = now + 150;
            check_overlay(now);
        }
        daemon_tick(now);
    }
}

/* ---------- CLI helpers ---------- */
static int cmd_context(long long wanted_id) {
    if (niri_find_socket() < 0) { fprintf(stderr, "niri socket not found\n"); return 1; }
    if (niri_initial_windows() < 0) { fprintf(stderr, "niri Windows failed\n"); return 1; }
    long long id = wanted_id >= 0 ? wanted_id : focused_id;
    if (id < 0) {
        char ns[256] = "";
        if (niri_focused_overlay(ns, sizeof(ns)) == 0) {
            Context c;
            make_overlay_context(ns, &c);
            printf("window=- app_id=%s pid=0\n", c.app_id);
            printf("context=%s kind=overlay(内存,默认英文)\n", c.key);
            return 0;
        }
        fprintf(stderr, "no focused window\n");
        return 1;
    }
    Context c;
    int cr = compute_context(id, &c);
    if (cr == -2) { fprintf(stderr, "window %lld foreground process not detected yet\n", id); return 1; }
    if (cr != 0) { fprintf(stderr, "window %lld not found\n", id); return 1; }
    printf("window=%lld app_id=%s pid=%ld\n", id, c.app_id, c.pid);
    printf("context=%s kind=%s term=%s fg=%s\n", c.key,
           c.kind == CTX_SHELL ? "shell(内存,默认英文)" :
           c.kind == CTX_OVERLAY ? "overlay(内存,默认英文)" : "persistent",
           c.term[0] ? c.term : "-", c.fg[0] ? c.fg : "-");
    return 0;
}

static int cmd_status(void) {
    const char *xdg = getenv("XDG_STATE_HOME");
    if (xdg && xdg[0]) snprintf(state_file, sizeof(state_file), "%s/fcitx5-context-state/state.json", xdg);
    else snprintf(state_file, sizeof(state_file), "%s/.local/state/fcitx5-context-state/state.json", getenv("HOME") ?: "/tmp");
    init_config_path();
    reload_config();
    load_state();
    printf("config=%s active_im=%s en_im=%s\n", config_file, active_im, en_im);
    for (int i = 0; i < nforce; i++)
        printf("force_im.%s=%s\n", force_rules[i].target, force_rules[i].state);
    char cur_im[128] = "";
    if (fcitx_current_im(cur_im, sizeof(cur_im)) == 0)
        printf("fcitx5 current=%s effective=%s\n", cur_im,
               strcmp(cur_im, en_im) == 0 ? "en" :
               (strstr(cur_im, "+en") ? "rime-en" : "on"));
    else
        printf("fcitx5 unavailable\n");
    printf("saved contexts (%d):\n", npersist);
    for (int i = 0; i < npersist; i++) printf("  %s = %s\n", persist[i].key, persist[i].state);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s [daemon|context [window_id]|status]\n", prog);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--debug") == 0) debug_enabled = 1;
        else if (strcmp(argv[i], "-v") == 0) debug_enabled = 1;
    }
    if (argc >= 2 && strcmp(argv[1], "context") == 0) {
        long long id = -1;
        if (argc >= 3) id = atoll(argv[2]);
        return cmd_context(id);
    }
    if (argc >= 2 && strcmp(argv[1], "status") == 0) return cmd_status();
    if (argc >= 2 && strcmp(argv[1], "daemon") == 0) return run_daemon();
    if (argc >= 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) { usage(argv[0]); return 0; }
    /* default: daemon */
    return run_daemon();
}
