#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/utsname.h>

#define W 800
#define H 420

static void esc(const char *s, char *out, size_t n) {
    size_t j = 0;
    for (size_t i = 0; s[i]; i++) {
        if (j + 4 >= n) break;  /* need room for "&amp;\0" */
        if (s[i] == '&') {
            out[j++] = '&'; out[j++] = 'a'; out[j++] = 'm'; out[j++] = 'p'; out[j++] = ';';
        } else if (s[i] == '<') {
            out[j++] = '&'; out[j++] = 'l'; out[j++] = 't'; out[j++] = ';';
        } else if (s[i] == '>') {
            out[j++] = '&'; out[j++] = 'g'; out[j++] = 't'; out[j++] = ';';
        } else {
            out[j++] = s[i];
        }
    }
    out[j] = '\0';
}

static int read_line(const char *path, char *buf, size_t sz) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(buf, sz, f)) { fclose(f); return -1; }
    fclose(f);
    return 0;
}

static long read_long(const char *path) {
    char buf[64];
    if (read_line(path, buf, sizeof buf) < 0) return -1;
    return strtol(buf, NULL, 10);
}

static void draw_bar(int x, int y, int w, int h, double frac, const char *color) {
    printf("<rect x=\"%d\" y=\"%d\" width=\"%d\" height=\"%d\" fill=\"#333\" rx=\"4\"/>\n", x, y, w, h);
    int fw = (int)(w * frac);
    if (fw > 0) printf("<rect x=\"%d\" y=\"%d\" width=\"%d\" height=\"%d\" fill=\"%s\" rx=\"4\"/>\n", x, y, fw, h, color);
}

static void draw_text(int x, int y, const char *text, const char *color, int size) {
    char esc_buf[256];
    esc(text, esc_buf, sizeof esc_buf);
    printf("<text x=\"%d\" y=\"%d\" fill=\"%s\" font-family=\"monospace\" font-size=\"%d\">%s</text>\n",
           x, y, color, size, esc_buf);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: pulse ROOT\n"); return 1; }
    const char *root = argv[1];
    char path[512];

    /* uptime */
    double uptime = 0;
    snprintf(path, sizeof path, "%s/proc/uptime", root);
    {
        char buf[64];
        if (read_line(path, buf, sizeof buf) == 0) uptime = atof(buf);
    }
    int hours = (int)(uptime / 3600);
    int mins = ((int)uptime % 3600) / 60;

    /* kernel */
    char kernel[64] = "unknown";
    snprintf(path, sizeof path, "%s/proc/sys/kernel/osrelease", root);
    {
        char buf[128];
        if (read_line(path, buf, sizeof buf) == 0) {
            char *dash = strchr(buf, '-');
            if (dash) *dash = '\0';
            buf[strcspn(buf, "\n")] = '\0';
            size_t len = strlen(buf);
            if (len >= sizeof kernel) len = sizeof kernel - 1;
            memcpy(kernel, buf, len);
            kernel[len] = '\0';
        }
    }

    /* memory */
    long mem_total = 0, mem_avail = 0;
    snprintf(path, sizeof path, "%s/proc/meminfo", root);
    {
        char buf[256];
        FILE *f = fopen(path, "r");
        if (f) {
            while (fgets(buf, sizeof buf, f)) {
                if (strncmp(buf, "MemTotal:", 9) == 0) mem_total = strtol(buf + 10, NULL, 10);
                else if (strncmp(buf, "MemAvailable:", 13) == 0) mem_avail = strtol(buf + 15, NULL, 10);
            }
            fclose(f);
        }
    }
    /* battery */
    long batt = -1;
    snprintf(path, sizeof path, "%s/sys/class/power_supply/max77779-battery/capacity", root);
    batt = read_long(path);
    if (batt < 0) batt = -1;

    /* thermal zones */
    struct zone { const char *name; long temp; int found; } zones[6] = {
        {"big-thermal", -1, 0}, {"mid-thermal", -1, 0}, {"little-thermal", -1, 0},
        {"gpu-thermal", -1, 0}, {"tpu-thermal", -1, 0}, {"battery-thermal", -1, 0}
    };
    for (int i = 0; i < 32; i++) {
        snprintf(path, sizeof path, "%s/sys/class/thermal/thermal_zone%d/type", root, i);
        char type[64];
        if (read_line(path, type, sizeof type) < 0) continue;
        type[strcspn(type, "\n")] = '\0';
        for (int j = 0; j < 6; j++) {
            if (strcmp(type, zones[j].name) == 0) {
                snprintf(path, sizeof path, "%s/sys/class/thermal/thermal_zone%d/temp", root, i);
                long t = read_long(path);
                zones[j].temp = t;
                zones[j].found = 1;
                break;
            }
        }
    }

    /* SVG header */
    printf("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\">\n", W, H);
    printf("<rect width=\"%d\" height=\"%d\" fill=\"#1a1a2e\"/>\n", W, H);

    /* title */
    draw_text(40, 50, "Pixel 10 Pro XL on mainline Linux", "#e0e0e0", 24);
    /* kernel */
    char kbuf[128];
    snprintf(kbuf, sizeof kbuf, "Kernel %s", kernel);
    draw_text(40, 85, kbuf, "#a0a0a0", 16);
    /* uptime */
    char ubuf[64];
    snprintf(ubuf, sizeof ubuf, "Uptime %dh %dm", hours, mins);
    draw_text(40, 110, ubuf, "#a0a0a0", 16);

    /* memory bar */
    int mem_ok = (mem_total > 0);
    double mem_frac = mem_ok ? (double)(mem_total - mem_avail) / mem_total : 0;
    draw_text(40, 145, "Memory", "#a0a0a0", 14);
    if (mem_ok) {
        draw_bar(190, 135, 300, 16, mem_frac, "#4a9eff");
        char mem_buf[32];
        snprintf(mem_buf, sizeof mem_buf, "%.0f%%", mem_frac * 100);
        draw_text(500, 148, mem_buf, "#a0a0a0", 14);
    } else {
        draw_text(500, 148, "unknown", "#666", 14);
    }

    /* battery bar */
    int batt_ok = (batt >= 0);
    draw_text(40, 175, "Battery", "#a0a0a0", 14);
    if (batt_ok) {
        draw_bar(190, 165, 300, 16, (double)batt / 100.0, "#4aff4a");
        char batt_buf[32];
        snprintf(batt_buf, sizeof batt_buf, "%ld%%", batt);
        draw_text(500, 178, batt_buf, "#a0a0a0", 14);
    } else {
        draw_text(500, 178, "unknown", "#666", 14);
    }

    /* thermal zones */
    int y = 210;
    for (int i = 0; i < 6; i++) {
        draw_text(40, y + 12, zones[i].name, "#a0a0a0", 14);
        if (!zones[i].found) {
            draw_text(500, y + 12, "unknown", "#666", 14);
        } else if (zones[i].temp < 0) {
            draw_text(500, y + 12, "asleep", "#666", 14);
        } else {
            double temp_c = (double)zones[i].temp / 1000.0;
            double frac = temp_c / 100.0;
            if (frac > 1.0) frac = 1.0;
            const char *color = (temp_c < 50) ? "#4aff4a" : (temp_c < 70) ? "#ffa500" : "#ff4444";
            draw_bar(190, y, 300, 16, frac, color);
            char tbuf[32];
            snprintf(tbuf, sizeof tbuf, "%.1f C", temp_c);
            draw_text(500, y + 12, tbuf, "#a0a0a0", 14);
        }
        y += 28;
    }

    /* footer */
    draw_text(40, 400, "Written, compiled and tested by Qwen, running on this phone.", "#666", 12);

    printf("</svg>\n");
    return 0;
}