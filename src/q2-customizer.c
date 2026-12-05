#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include "stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define SOCK_PATH        "/tmp/q2-customizer.browse.sock"
#define ART_DIR          "/tmp/q2-customizer.art"
#define BASE_DIR         "/mnt/mmc/.customizer"
#define FONTS_DIR        BASE_DIR "/fonts"
#define BGS_DIR          BASE_DIR "/backgrounds"
#define ACTIVE_FONT_FILE BASE_DIR "/active_font.txt"
#define ACTIVE_BG_FILE   BASE_DIR "/active_bg.txt"
#define BOOT_TARGET      "/mnt/data/boot-target"
#define BOOT_ID          "custboot"
#define BOOT_DIR         "/mnt/mmc/." BOOT_ID
#define BOOT_Q2APP       BOOT_DIR "/q2app"
#define BOOT_SCRIPT      BOOT_DIR "/q2-" BOOT_ID
#define MAX_ITEMS        48

static volatile sig_atomic_t running = 1;

static void on_sig(int sig) {
    (void)sig;
    running = 0;
}

static uint32_t fnv1a_bytes(uint32_t h, const unsigned char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h ^= s[i];
        h *= 16777619u;
    }
    return h;
}

static uint32_t art_key(const char *uri, const char *ctx) {
    uint32_t h = 2166136261u;
    h = fnv1a_bytes(h, (const unsigned char *)uri, strlen(uri));
    h = fnv1a_bytes(h, (const unsigned char *)"\t", 1);
    h = fnv1a_bytes(h, (const unsigned char *)ctx, strlen(ctx));
    return h;
}

static int ends_with_ci(const char *s, const char *ext) {
    size_t n = strlen(s), m = strlen(ext);
    if (n <= m || s[0] == '.') return 0;
    const char *e = s + n - m;
    for (size_t i = 0; i < m; i++) {
        if (tolower((unsigned char)e[i]) != tolower((unsigned char)ext[i])) return 0;
    }
    return 1;
}

static int is_font_file(const char *s) { return ends_with_ci(s, ".ttf"); }
static int is_bg_file(const char *s) {
    return ends_with_ci(s, ".png") || ends_with_ci(s, ".jpg") || ends_with_ci(s, ".jpeg");
}
static int cmp_str(const void *a, const void *b) {
    return strcasecmp(*(const char *const *)a, *(const char *const *)b);
}

static void unescape_field(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (r[0] == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hex[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(hex, NULL, 16);
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = 0;
}

static void append_escaped(char *dst, size_t cap, size_t *pos, const char *s) {
    for (; *s && *pos + 4 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '%') { memcpy(dst + *pos, "%25", 3); *pos += 3; }
        else if (c == '\t') { memcpy(dst + *pos, "%09", 3); *pos += 3; }
        else if (c == '\n') { memcpy(dst + *pos, "%0A", 3); *pos += 3; }
        else if (c == '\r') { memcpy(dst + *pos, "%0D", 3); *pos += 3; }
        else { dst[(*pos)++] = (char)c; }
    }
}

static void append_str(char *dst, size_t cap, size_t *pos, const char *s) {
    size_t n = strlen(s);
    if (*pos + n >= cap) n = cap - *pos - 1;
    memcpy(dst + *pos, s, n);
    *pos += n;
    dst[*pos] = 0;
}

static void append_row(char *dst, size_t cap, size_t *pos,
                       const char *kind, const char *uri,
                       const char *title, const char *sub,
                       const char *ctx) {
    append_escaped(dst, cap, pos, kind);
    append_str(dst, cap, pos, "\t");
    append_escaped(dst, cap, pos, uri);
    append_str(dst, cap, pos, "\t");
    append_escaped(dst, cap, pos, title);
    append_str(dst, cap, pos, "\t");
    append_escaped(dst, cap, pos, sub);
    append_str(dst, cap, pos, "\t");
    append_escaped(dst, cap, pos, ctx);
    append_str(dst, cap, pos, "\t\n");
}

static void read_line_file(const char *path, char *buf, size_t cap) {
    buf[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(buf, (int)cap, f)) {
        size_t n = strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    }
    fclose(f);
}

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int safe_name(const char *name) {
    if (!name || !name[0]) return 0;
    if (strchr(name, '/') || strchr(name, '\\') || strstr(name, "..")) return 0;
    return 1;
}

static void stage_bg_thumb(const char *bg_name, const char *uri, const char *ctx) {
    mkdir(ART_DIR, 0755);
    uint32_t k = art_key(uri, ctx);
    char dst[256], tmp[272], src[512];
    snprintf(dst, sizeof(dst), "%s/%08x.jpg", ART_DIR, k);
    if (file_exists(dst)) return;

    snprintf(src, sizeof(src), "%s/%s", BGS_DIR, bg_name);
    int w = 0, h = 0, comp = 0;
    unsigned char *img = stbi_load(src, &w, &h, &comp, 3);
    if (!img || w <= 0 || h <= 0) {
        if (img) stbi_image_free(img);
        return;
    }

    int side = (w < h) ? w : h;
    int ox = (w - side) / 2;
    int oy = (h - side) / 2;
    const int TW = 128, TH = 128;
    unsigned char *out = (unsigned char *)malloc((size_t)(TW * TH * 3));
    if (out) {
        for (int ty = 0; ty < TH; ty++) {
            int y0 = oy + (ty * side) / TH;
            int y1 = oy + ((ty + 1) * side) / TH;
            if (y1 <= y0) y1 = y0 + 1;
            if (y1 > h) y1 = h;
            for (int tx = 0; tx < TW; tx++) {
                int x0 = ox + (tx * side) / TW;
                int x1 = ox + ((tx + 1) * side) / TW;
                if (x1 <= x0) x1 = x0 + 1;
                if (x1 > w) x1 = w;
                unsigned r = 0, g = 0, b = 0, cnt = 0;
                for (int sy = y0; sy < y1; sy++) {
                    const unsigned char *row = img + ((size_t)sy * (size_t)w + (size_t)x0) * 3;
                    for (int sx = x0; sx < x1; sx++, row += 3) {
                        r += row[0]; g += row[1]; b += row[2]; cnt++;
                    }
                }
                unsigned char *p = out + ((size_t)ty * (size_t)TW + (size_t)tx) * 3;
                p[0] = (unsigned char)(r / cnt);
                p[1] = (unsigned char)(g / cnt);
                p[2] = (unsigned char)(b / cnt);
            }
        }
        snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
        if (stbi_write_jpg(tmp, TW, TH, 3, out, 88)) {
            rename(tmp, dst);
        } else {
            unlink(tmp);
        }
        free(out);
    }
    stbi_image_free(img);
}

static void ensure_boot_shim(void) {
    mkdir(BOOT_DIR, 0755);
    FILE *f = fopen(BOOT_Q2APP, "wb");
    if (f) {
        fputs("name=Customizer Boot\nhidden=1\ntakeover=1\nwifi=0\nstop=0\n", f);
        fclose(f);
    }
    f = fopen(BOOT_SCRIPT, "wb");
    if (f) {
        fputs(
            "#!/bin/sh\n"
            "BASE=\"/mnt/mmc/.customizer\"\n"
            "FONT_DIR=\"/release/assets/default/raw/fonts\"\n"
            "ACTIVE_FONT=\"$BASE/active_font.txt\"\n"
            "ACTIVE_BG=\"$BASE/active_bg.txt\"\n"
            "NP_BIN_SRC=\"$BASE/playing_page.bin\"\n"
            "NP_BG_DST=\"/release/assets/default/raw/images/xx/menu_coverflowdown.png\"\n"
            "NP_BIN_DST=\"/release/assets/default/raw/ui/playing_page.bin\"\n"
            "\n"
            "if [ -f \"$ACTIVE_FONT\" ]; then\n"
            "    FONT_NAME=$(cat \"$ACTIVE_FONT\" | tr -d '\\r\\n')\n"
            "    SRC=\"$BASE/fonts/$FONT_NAME\"\n"
            "    if [ -n \"$FONT_NAME\" ] && [ -f \"$SRC\" ]; then\n"
            "        echo \"Boot applying font: $FONT_NAME\"\n"
            "        cp -f \"$SRC\" /tmp/q2-custom-font.ttf && mount --bind /tmp/q2-custom-font.ttf \"$FONT_DIR/default.ttf\"\n"
            "    fi\n"
            "fi\n"
            "\n"
            "if [ -f \"$ACTIVE_BG\" ]; then\n"
            "    BG_NAME=$(cat \"$ACTIVE_BG\" | tr -d '\\r\\n')\n"
            "    BG_SRC=\"$BASE/backgrounds/$BG_NAME\"\n"
            "    if [ -n \"$BG_NAME\" ] && [ -f \"$BG_SRC\" ] && [ -f \"$NP_BIN_SRC\" ] && [ -f \"$NP_BG_DST\" ] && [ -f \"$NP_BIN_DST\" ]; then\n"
            "        echo \"Boot applying Now Playing bg: $BG_NAME\"\n"
            "        cp -f \"$BG_SRC\" /tmp/np_bg.png && mount --bind /tmp/np_bg.png \"$NP_BG_DST\"\n"
            "        cp -f \"$NP_BIN_SRC\" /tmp/playing_page.bin && mount --bind /tmp/playing_page.bin \"$NP_BIN_DST\"\n"
            "    fi\n"
            "fi\n"
            "\n"
            "exit 0\n",
            f);
        fclose(f);
        chmod(BOOT_SCRIPT, 0755);
    }
}

static void remove_boot_shim(void) {
    unlink(BOOT_Q2APP);
    unlink(BOOT_SCRIPT);
    unlink(BOOT_DIR "/q2-" BOOT_ID ".log");
    rmdir(BOOT_DIR);
}

static void update_boot_target(void) {
    char af[256], ab[256];
    read_line_file(ACTIVE_FONT_FILE, af, sizeof(af));
    read_line_file(ACTIVE_BG_FILE, ab, sizeof(ab));
    if (af[0] || ab[0]) {
        ensure_boot_shim();
        FILE *b = fopen(BOOT_TARGET, "w");
        if (b) { fprintf(b, "%s\n", BOOT_ID); fclose(b); }
    } else {
        unlink(BOOT_TARGET);
        remove_boot_shim();
    }
}

static void trigger_reboot(void) {
    sync();
    pid_t p = fork();
    if (p == 0) {
        usleep(400000);
        execl("/sbin/reboot", "reboot", (char *)NULL);
        execl("/bin/busybox", "busybox", "reboot", (char *)NULL);
        _exit(1);
    }
}

static void handle_client(int cfd) {
    char req[8192];
    size_t rlen = 0;
    while (rlen + 1 < sizeof(req)) {
        ssize_t n = read(cfd, req + rlen, sizeof(req) - 1 - rlen);
        if (n <= 0) break;
        rlen += (size_t)n;
    }
    req[rlen] = 0;

    char *nl = strchr(req, '\n');
    if (!nl || strncmp(req, "Q2SPOT/1", 8) != 0) return;

    char *line = nl + 1;
    char *nl2 = strchr(line, '\n');
    if (nl2) *nl2 = 0;
    size_t llen = strlen(line);
    if (llen > 0 && line[llen - 1] == '\r') line[llen - 1] = 0;

    char *fields[8] = {0};
    int nf = 0;
    char *p = line;
    while (p && nf < 8) {
        fields[nf++] = p;
        char *tab = strchr(p, '\t');
        if (tab) { *tab = 0; p = tab + 1; } else break;
    }
    for (int i = 0; i < nf; i++) unescape_field(fields[i]);

    const char *id = (nf >= 1 && fields[0][0]) ? fields[0] : "1";
    const char *op = (nf >= 2) ? fields[1] : "";
    const char *arg = (nf >= 3) ? fields[2] : "";

    static char resp[65536];
    size_t pos = 0;
    resp[0] = 0;
    append_str(resp, sizeof(resp), &pos, "Q2SPOT/1\n");

    if (strcmp(op, "menu") == 0 || strcmp(op, "home") == 0) {
        char af[256], ab[256];
        read_line_file(ACTIVE_FONT_FILE, af, sizeof(af));
        read_line_file(ACTIVE_BG_FILE, ab, sizeof(ab));

        append_str(resp, sizeof(resp), &pos, id);
        append_str(resp, sizeof(resp), &pos, "\tok\t\t\n");
        append_row(resp, sizeof(resp), &pos, "list", "fonts",
                   "Fonts", af[0] ? af : "Stock", "");
        append_row(resp, sizeof(resp), &pos, "list", "backgrounds",
                   "Now Playing Background", ab[0] ? ab : "Stock (Solid Color)", "");
        append_row(resp, sizeof(resp), &pos, "action", "reboot_apply",
                   "Restart to Apply Changes", "Reboot Q2 to apply all changes", "");
    } else if (strcmp(op, "fonts") == 0) {
        char af[256];
        read_line_file(ACTIVE_FONT_FILE, af, sizeof(af));
        append_str(resp, sizeof(resp), &pos, id);
        append_str(resp, sizeof(resp), &pos, "\tok\t\t\n");

        char *items[MAX_ITEMS];
        int n = 0;
        DIR *d = opendir(FONTS_DIR);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL && n < MAX_ITEMS) {
                if (is_font_file(e->d_name)) items[n++] = strdup(e->d_name);
            }
            closedir(d);
        }
        if (n > 1) qsort(items, (size_t)n, sizeof(char *), cmp_str);
        for (int i = 0; i < n; i++) {
            int is_act = (af[0] && strcmp(af, items[i]) == 0);
            append_row(resp, sizeof(resp), &pos, "action", "set_font",
                       items[i], is_act ? "Selected" : "Tap to select", items[i]);
            free(items[i]);
        }
        append_row(resp, sizeof(resp), &pos, "action", "set_font",
                   "Stock Font", af[0] ? "Use Q2 Pod native font" : "Selected", "__stock__");
    } else if (strcmp(op, "backgrounds") == 0) {
        char ab[256];
        read_line_file(ACTIVE_BG_FILE, ab, sizeof(ab));
        append_str(resp, sizeof(resp), &pos, id);
        append_str(resp, sizeof(resp), &pos, "\tok\t\t\n");

        char *items[MAX_ITEMS];
        int n = 0;
        DIR *d = opendir(BGS_DIR);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL && n < MAX_ITEMS) {
                if (is_bg_file(e->d_name)) items[n++] = strdup(e->d_name);
            }
            closedir(d);
        }
        if (n > 1) qsort(items, (size_t)n, sizeof(char *), cmp_str);
        for (int i = 0; i < n; i++) {
            int is_act = (ab[0] && strcmp(ab, items[i]) == 0);
            stage_bg_thumb(items[i], "set_bg", items[i]);
            append_row(resp, sizeof(resp), &pos, "action", "set_bg",
                       items[i], is_act ? "Selected" : "Tap to select", items[i]);
            free(items[i]);
        }
        append_row(resp, sizeof(resp), &pos, "action", "set_bg",
                   "Stock (Solid Color)", ab[0] ? "Use theme solid background" : "Selected", "__stock__");
    } else if (strcmp(op, "set_font") == 0) {
        if (strcmp(arg, "__stock__") == 0) {
            unlink(ACTIVE_FONT_FILE);
            update_boot_target();
            append_str(resp, sizeof(resp), &pos, id);
            append_str(resp, sizeof(resp), &pos, "\tok\tSaved (Restart to apply)\t\n");
        } else if (safe_name(arg) && is_font_file(arg)) {
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", FONTS_DIR, arg);
            if (file_exists(full)) {
                FILE *f = fopen(ACTIVE_FONT_FILE, "w");
                if (f) { fprintf(f, "%s\n", arg); fclose(f); }
                update_boot_target();
                append_str(resp, sizeof(resp), &pos, id);
                append_str(resp, sizeof(resp), &pos, "\tok\tSaved (Restart to apply)\t\n");
            } else {
                append_str(resp, sizeof(resp), &pos, id);
                append_str(resp, sizeof(resp), &pos, "\terror\tFont file not found\t\n");
            }
        } else {
            append_str(resp, sizeof(resp), &pos, id);
            append_str(resp, sizeof(resp), &pos, "\terror\tInvalid font\t\n");
        }
    } else if (strcmp(op, "set_bg") == 0) {
        if (strcmp(arg, "__stock__") == 0) {
            unlink(ACTIVE_BG_FILE);
            update_boot_target();
            append_str(resp, sizeof(resp), &pos, id);
            append_str(resp, sizeof(resp), &pos, "\tok\tSaved (Restart to apply)\t\n");
        } else if (safe_name(arg) && is_bg_file(arg)) {
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", BGS_DIR, arg);
            if (file_exists(full)) {
                FILE *f = fopen(ACTIVE_BG_FILE, "w");
                if (f) { fprintf(f, "%s\n", arg); fclose(f); }
                update_boot_target();
                append_str(resp, sizeof(resp), &pos, id);
                append_str(resp, sizeof(resp), &pos, "\tok\tSaved (Restart to apply)\t\n");
            } else {
                append_str(resp, sizeof(resp), &pos, id);
                append_str(resp, sizeof(resp), &pos, "\terror\tBackground not found\t\n");
            }
        } else {
            append_str(resp, sizeof(resp), &pos, id);
            append_str(resp, sizeof(resp), &pos, "\terror\tInvalid background\t\n");
        }
    } else if (strcmp(op, "reboot_apply") == 0) {
        append_str(resp, sizeof(resp), &pos, id);
        append_str(resp, sizeof(resp), &pos, "\tok\tRestarting Q2...\t\n");
        write(cfd, resp, pos);
        close(cfd);
        trigger_reboot();
        return;
    } else {
        append_str(resp, sizeof(resp), &pos, id);
        append_str(resp, sizeof(resp), &pos, "\terror\tUnknown op\t\n");
    }

    write(cfd, resp, pos);
}

int main(void) {
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    unlink(SOCK_PATH);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) return 1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", SOCK_PATH);

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sfd);
        return 1;
    }
    chmod(SOCK_PATH, 0666);
    if (listen(sfd, 8) < 0) {
        close(sfd);
        unlink(SOCK_PATH);
        return 1;
    }

    while (running) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        handle_client(cfd);
        close(cfd);
    }

    close(sfd);
    unlink(SOCK_PATH);
    return 0;
}
