/*
 * jtnetworks — a small, zen-styled network control panel.
 *
 * Wayland + cairo + Pango. No X11, no GTK, no Qt.
 *
 *   make
 *   ./jtnetworks
 *   ./jtnetworks '#748382'   (optional accent override)
 *   ./jtnetworks rainbow    (cycle accent colours, or --rainbow)
 *   ./jtnetworksctl accent '#748382'   (change accent while running)
 *   ./jtnetworksctl rainbow [on|off|toggle]   (toggle if omitted)
 *   ./jtnetworksctl fonts   (re-read /etc/jt/fonts.conf while running)
 *
 * Controls:
 *   Tab / Left / Right   switch between Wi-Fi and Bluetooth
 *   1 / 2                jump to Wi-Fi / Bluetooth
 *   Space / Enter        toggle the active radio
 *   S                    scan for Wi-Fi networks
 *   Esc / q              quit
 *   Drag header          move the window
 *
 *   Click a Wi-Fi row    connect, or activate a saved profile
 *   Type / Backspace     edit the password in that dialog
 *   Enter / Esc          connect / cancel in that dialog
 *   Row buttons          disconnect or forget saved networks/devices
 *
 * Both radios use shared libraries: Wi-Fi through libnm (NetworkManager's
 * client library) and Bluetooth through BlueZ's D-Bus API via GDBus. No
 * helper processes are spawned. State is read back after a change so the
 * panel reflects the real radios. Saved Wi-Fi profiles stay in the list
 * even when out of range, and pairing a new Bluetooth device uses the same
 * one-shot BlueZ calls as Blueman: Pair, Trusted=true, then Connect.
 *
 * Palette from ~/JTLab/config.h:
 *   bg #030303, fg #FFFFFF, borders #404040,
 *   accent #E8A03C (overridable), success #66B366, font Liberation.
 */

#define _GNU_SOURCE

#include <cairo/cairo.h>
#include <pango/pangocairo.h>
#include <fontconfig/fontconfig.h>
#include <NetworkManager.h>
#include <gio/gio.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-client-protocol.h"
#include "xdg-toplevel-icon-client-protocol.h"
#include "cursor-shape-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* BlueZ D-Bus API.  Bluetooth state and actions go through the system
 * bus, the same way Wi-Fi goes through libnm's D-Bus calls. */
#define BLUEZ_SERVICE              "org.bluez"
#define BLUEZ_ROOT_PATH            "/"
#define BLUEZ_AGENT_MANAGER_PATH   "/org/bluez"
#define BLUEZ_ADAPTER_IFACE        "org.bluez.Adapter1"
#define BLUEZ_DEVICE_IFACE         "org.bluez.Device1"
#define BLUEZ_AGENT_IFACE          "org.bluez.Agent1"
#define BLUEZ_AGENT_MANAGER_IFACE  "org.bluez.AgentManager1"
#define BLUEZ_AGENT_PATH           "/org/jtnetworks/BlueZAgent"
#define BLUEZ_PROPERTIES_IFACE     "org.freedesktop.DBus.Properties"
#define BLUEZ_OBJECT_MANAGER_IFACE "org.freedesktop.DBus.ObjectManager"
#define BLUEZ_MANAGED_OBJECTS_TYPE "(a{oa{sa{sv}}})"
#define BT_STATE_TIMEOUT_MS        2000
#define BT_ACTION_TIMEOUT_MS       30000
#define BT_CONNECT_TIMEOUT_MS      60000
#define BT_PAIR_TIMEOUT_MS         120000
#define BT_SET_TIMEOUT_MS          5000
#define BT_STOP_TIMEOUT_MS         1500
#define BT_AUTO_CONNECT_TIMEOUT_MS 10000
#define BT_AUTO_INTERVAL_SEC       15.0
#define WIFI_SCAN_ANIM_MIN_SECONDS 2.0

/* In-flight Bluetooth operations, tracked like the libnm async ops. */
enum { BT_OP_POWER = 20 };

/* ------------------------------------------------------------------ */
/*  Look & feel                                                        */
/* ------------------------------------------------------------------ */

#define WIN_W_DESIGN 880.0
#define WIN_H_DESIGN 600.0
static double WIN_W = WIN_W_DESIGN;
static double WIN_H = WIN_H_DESIGN;

/* Idle decorative motion.  The static UI is cached, so this is cheap. */
#define AMBIENT_FPS 30.0
/* Tab crossfades should feel fluid rather than stepped. */
#define TAB_FPS 60.0

#define SIDEBAR_X 14.0
#define SIDEBAR_Y 14.0
#define SIDEBAR_W 200.0
#define SIDEBAR_H (WIN_H - 28.0)

#define CONTENT_X 240.0
#define CONTENT_W (WIN_W - CONTENT_X - 24.0)

#define HERO_Y 108.0
#define HERO_H 158.0
#define HERO_STAT_X (CONTENT_X + 142.0)
#define HERO_STAT_VALUE_Y (HERO_Y + 118.0)
#define HERO_DISCOVERABLE_X (HERO_STAT_X + 294.0)
#define HERO_DISCOVERABLE_HIT_W 44.0
#define HERO_DISCOVERABLE_HIT_H 20.0
#define HERO_ADAPTER_HIT_Y (HERO_Y + 100.0)
#define HERO_ADAPTER_HIT_W 132.0
#define HERO_ADAPTER_HIT_H 36.0
#define SECTION_Y 278.0
#define LIST_Y 306.0
#define ROW_H 54.0
#define ROW_GAP 8.0
#define ROW_STRIDE (ROW_H + ROW_GAP)
/* Fill the space down to the footer divider, leaving a small gap. */
#define LIST_VIEW_H (WIN_H - 46.0 - LIST_Y)
/* One extra row covers fractional offsets while easing. */
#define LIST_VISIBLE_ROWS ((int)((LIST_VIEW_H + ROW_GAP) / ROW_STRIDE) + 1)

/* Rows and the section action sit slightly inside the content edge; the
 * scrollbar lives in the gap to their right. */
#define LIST_RIGHT_PAD 14.0
#define LIST_RIGHT (CONTENT_X + CONTENT_W - LIST_RIGHT_PAD)
#define LIST_W (LIST_RIGHT - CONTENT_X)

/* Compact row actions for saved / connected Wi-Fi networks. */
#define ROW_ACTION_H 20.0
#define ROW_ACTION_Y_OFF (ROW_H - 28.0)
#define ROW_ACTION_RIGHT_PAD 14.0
#define ROW_ACTION_GAP 6.0
#define ROW_ACTION_FORGET_W 56.0
#define ROW_ACTION_TRUST_W 56.0
#define ROW_ACTION_DISCONNECT_W 82.0

#define TOGGLE_X (WIN_W - 120.0)
#define TOGGLE_Y 32.0
#define TOGGLE_W 62.0
#define TOGGLE_H 32.0

/* Wi-Fi connection dialog */
#define MODAL_W 380.0
#define MODAL_H 236.0
#define MODAL_X ((WIN_W - MODAL_W) / 2.0)
#define MODAL_Y ((WIN_H - MODAL_H) / 2.0)
#define MODAL_PAD 24.0
#define MODAL_FIELD_Y (MODAL_Y + 96.0)
#define MODAL_FIELD_H 44.0
#define MODAL_BTN_Y (MODAL_Y + 174.0)
#define MODAL_BTN_H 38.0
#define MODAL_BTN_W 120.0

/* Compact pairing popup. BlueZ can ask the agent while Device1.Connect is
 * still in flight, so the request is drawn as a small card over the panel
 * instead of the full Wi-Fi-style dialog. */
#define PAIR_POPUP_W 360.0
#define PAIR_POPUP_H 172.0
#define PAIR_POPUP_X ((WIN_W - PAIR_POPUP_W) / 2.0)
#define PAIR_POPUP_Y (WIN_H - PAIR_POPUP_H - 54.0)
#define PAIR_POPUP_PAD 18.0
#define PAIR_POPUP_FIELD_Y (PAIR_POPUP_Y + 80.0)
#define PAIR_POPUP_FIELD_H 32.0
#define PAIR_POPUP_BTN_Y (PAIR_POPUP_Y + 124.0)
#define PAIR_POPUP_BTN_H 30.0
#define PAIR_POPUP_BTN_W 96.0

/* Adapter picker. Its top-left corner hangs just below the hero card. */
#define BT_ADAPTER_CARD_Y (WIN_H - 100.0)
#define BT_ADAPTER_CARD_H 46.0
#define BT_PICKER_W 282.0
#define BT_PICKER_HEADER_H 30.0
#define BT_PICKER_ITEM_H 34.0
#define BT_PICKER_PAD 5.0

#define FONT_FAMILY_DEFAULT "Monospace"
/* Shared interface font, read from /etc/jt/fonts.conf (written by jtsettings). */
static char g_font_family[128] = FONT_FAMILY_DEFAULT;

#define C_BG        0x030303
#define C_BG_TOP    0x090A0B
#define C_FG        0xFFFFFF
#define C_DIM       0x9A9A9A
#define C_MUTED     0x707070
#define C_FAINT     0x5C5C5C
#define C_BORDER    0x404040
#define C_CARD      0x0D0E0F
#define C_CARD_HI   0x131416
#define C_TRACK     0x1A1B1D
#define C_GREEN     0x66B366
#define C_RED       0xD06B6B

/* The accent can be overridden at launch.  These aliases keep the drawing
 * code unchanged while allowing the values to be replaced at runtime. */
static unsigned accent_rgb = 0xE8A03C;
static unsigned accent_hi_rgb = 0xF2B25C;
static unsigned accent_lo_rgb = 0xCE8A2F;
static unsigned on_accent_rgb = 0x14100A;
/* Rainbow mode cycles the accent; the base colour is restored when it is
 * switched off so an explicit accent is never lost. */
static unsigned accent_base_rgb = 0xE8A03C;
static int rainbow_mode = 0;
static double rainbow_start = 0.0;
#define C_ACCENT    accent_rgb
#define C_ACCENT_HI accent_hi_rgb
#define C_ACCENT_LO accent_lo_rgb
#define C_ON_ACCENT on_accent_rgb

#define PI 3.14159265358979323846

#define MAX_NETS 16
#define MAX_SAVED 16
#define MAX_CANDIDATES 96
#define MAX_BT   4
#define MAX_BT_FOUND 8
#define MAX_BT_ADAPTERS 8
#define MAX_BT_AUTO 32

#define R_(h) ((((h) >> 16) & 0xFF) / 255.0)
#define G_(h) ((((h) >> 8) & 0xFF) / 255.0)
#define B_(h) (((h) & 0xFF) / 255.0)

static void rgba(cairo_t *cr, unsigned hex, double a)
{
    cairo_set_source_rgba(cr, R_(hex), G_(hex), B_(hex), a);
}

static void rounded_rect(cairo_t *cr, double x, double y,
                         double w, double h, double r)
{
    double d = 2.0 * r;
    if (d > w) d = w;
    if (d > h) d = h;
    r = d / 2.0;

    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -PI / 2.0, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, PI / 2.0);
    cairo_arc(cr, x + r, y + h - r, r, PI / 2.0, PI);
    cairo_arc(cr, x + r, y + r, r, PI, 3.0 * PI / 2.0);
    cairo_close_path(cr);
}

static double mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double clampd(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int accent_hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int accent_parse(const char *s, unsigned *out)
{
    if (!s)
        return 0;
    if (*s == '#')
        s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    if (strlen(s) != 6)
        return 0;

    unsigned value = 0;
    for (int i = 0; i < 6; i++) {
        int nibble = accent_hex_nibble(s[i]);
        if (nibble < 0)
            return 0;
        value = (value << 4) | (unsigned)nibble;
    }
    *out = value;
    return 1;
}

static double accent_linear_channel(unsigned channel)
{
    double v = (double)channel / 255.0;
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static double accent_luminance(unsigned rgb)
{
    return 0.2126 * accent_linear_channel((rgb >> 16) & 0xFF) +
           0.7152 * accent_linear_channel((rgb >> 8) & 0xFF) +
           0.0722 * accent_linear_channel(rgb & 0xFF);
}

static double accent_contrast(double a, double b)
{
    if (a < b) {
        double t = a;
        a = b;
        b = t;
    }
    return (a + 0.05) / (b + 0.05);
}

static unsigned accent_ink(unsigned rgb)
{
    const unsigned dark = 0x14100A;
    const unsigned light = 0xF7F5F0;
    double background = accent_luminance(rgb);
    double dark_contrast = accent_contrast(background,
                                           accent_luminance(dark));
    double light_contrast = accent_contrast(background,
                                            accent_luminance(light));
    return light_contrast > dark_contrast ? light : dark;
}

static unsigned accent_mix(unsigned rgb, unsigned toward, double amount)
{
    int r1 = (int)((rgb >> 16) & 0xFF);
    int g1 = (int)((rgb >> 8) & 0xFF);
    int b1 = (int)(rgb & 0xFF);
    int r2 = (int)((toward >> 16) & 0xFF);
    int g2 = (int)((toward >> 8) & 0xFF);
    int b2 = (int)(toward & 0xFF);
    int r = (int)lround(r1 + (r2 - r1) * amount);
    int g = (int)lround(g1 + (g2 - g1) * amount);
    int b = (int)lround(b1 + (b2 - b1) * amount);
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b;
}

/* One full hue wheel every eight seconds, rendered as a saturated RGB
 * triple.  t is seconds since rainbow mode was switched on. */
static unsigned rainbow_color(double t)
{
    double phase = fmod(t, 8.0);
    if (phase < 0.0)
        phase += 8.0;
    double h = phase * 0.75;
    int i = (int)h;
    double f = h - i;
    double q = 1.0 - f;
    double r = 0.0, g = 0.0, b = 0.0;
    switch (i) {
    case 0: r = 1.0; g = f;   b = 0.0; break;
    case 1: r = q;   g = 1.0; b = 0.0; break;
    case 2: r = 0.0; g = 1.0; b = f;   break;
    case 3: r = 0.0; g = q;   b = 1.0; break;
    case 4: r = f;   g = 0.0; b = 1.0; break;
    default:r = 1.0; g = 0.0; b = q;   break;
    }
    return ((unsigned)lround(r * 255.0) << 16) |
           ((unsigned)lround(g * 255.0) << 8) |
           (unsigned)lround(b * 255.0);
}

static void accent_apply(unsigned rgb)
{
    accent_rgb = rgb;
    accent_hi_rgb = accent_mix(rgb, 0xFFFFFF, 0.16);
    accent_lo_rgb = accent_mix(rgb, 0x000000, 0.14);
    on_accent_rgb = accent_ink(rgb);
}

static void accent_set(unsigned rgb)
{
    rainbow_mode = 0;   /* an explicit colour takes over */
    accent_base_rgb = rgb;
    accent_apply(rgb);
}

static void rainbow_set(int on, double t)
{
    int was_on = rainbow_mode;
    rainbow_mode = on ? 1 : 0;
    if (rainbow_mode) {
        if (!was_on) {
            rainbow_start = t;
            accent_apply(rainbow_color(0.0));
        }
    } else if (was_on) {
        accent_apply(accent_base_rgb);
    }
}

/* Returns 1 only when the quantized hue actually changed, so the cached UI is
 * not rebuilt on frames where the displayed RGB is identical. */
static int accent_tick(double t)
{
    if (!rainbow_mode)
        return 0;
    unsigned rgb = rainbow_color(t - rainbow_start);
    if (rgb == accent_rgb)
        return 0;
    accent_apply(rgb);
    return 1;
}

/* Remove a leading '#RRGGBB' (or '#RRGGBB' with quotes removed by the shell),
 * a bare leading RRGGBB, an explicit --accent COLOR, or a rainbow flag from
 * argv. */
static int accent_cli(int *argc, char **argv)
{
    for (int i = 1; i < *argc; i++) {
        const char *value = NULL;
        int consumed = 0;

        if (!strcmp(argv[i], "--rainbow") || !strcmp(argv[i], "rainbow")) {
            rainbow_set(1, mono_sec());
            for (int j = i; j + 1 < *argc; j++)
                argv[j] = argv[j + 1];
            (*argc)--;
            i--;
            continue;
        }

        if (!strcmp(argv[i], "--accent")) {
            if (i + 1 >= *argc) {
                fprintf(stderr, "%s: --accent requires a color\n", argv[0]);
                return 0;
            }
            value = argv[i + 1];
            consumed = 2;
        } else if (!strncmp(argv[i], "--accent=", 9)) {
            value = argv[i] + 9;
            consumed = 1;
        } else if (argv[i][0] == '#') {
            value = argv[i];
            consumed = 1;
        } else if (i == 1) {
            unsigned candidate;
            if (accent_parse(argv[i], &candidate)) {
                value = argv[i];
                consumed = 1;
            }
        }

        if (!value)
            continue;

        unsigned rgb;
        if (!accent_parse(value, &rgb)) {
            fprintf(stderr,
                    "%s: invalid accent color '%s' (expected #RRGGBB)\n",
                    argv[0], value);
            return 0;
        }
        accent_set(rgb);

        for (int j = i; j + consumed < *argc; j++)
            argv[j] = argv[j + consumed];
        *argc -= consumed;
        i--;
    }
    return 1;
}

static double approach(double cur, double target, double dt, double speed)
{
    return cur + (target - cur) * (1.0 - exp(-dt * speed));
}

/* ------------------------------------------------------------------ */
/*  Text                                                               */
/* ------------------------------------------------------------------ */

/* Disable font antialiasing process-wide: merge a late rule into our private
 * fontconfig configuration before the first layout is created.  Using "assign"
 * makes this win over any host rule that enables antialiasing.  This is
 * process-local and happens before any font lookups. */
static void disable_font_antialiasing(void)
{
    static const char cfg_xml[] =
        "<?xml version=\"1.0\"?>"
        "<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">"
        "<fontconfig>"
        "  <match target=\"font\">"
        "    <edit mode=\"assign\" name=\"antialias\"><bool>false</bool></edit>"
        "  </match>"
        "</fontconfig>";

    FcConfig *cfg = FcConfigGetCurrent();
    if (!cfg)
        return;
    if (!FcConfigParseAndLoadFromMemory(cfg,
                                        (const FcChar8 *)cfg_xml, FcFalse))
        return;
    FcConfigSetCurrent(cfg);
    FcConfigBuildFonts(cfg);
}

/* Explicit Pango font options override anything derived from the target
 * surface, so every glyph renders without antialiasing. */
static void font_antialias_off(PangoLayout *layout)
{
    cairo_font_options_t *opts = cairo_font_options_create();
    cairo_font_options_set_antialias(opts, CAIRO_ANTIALIAS_NONE);
    pango_cairo_context_set_font_options(pango_layout_get_context(layout), opts);
    cairo_font_options_destroy(opts);
}

enum { ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT };

typedef struct {
    int key;
    PangoFontDescription *fd;
} FontEnt;

#define FONT_CACHE 256
static FontEnt g_fonts[FONT_CACHE];
static int g_font_count;

static void font_apply(PangoLayout *l, double size, int weight)
{
    int key = (int)lround(size * 10.0) * 10000 + weight;
    PangoFontDescription *fd = NULL;
    int transient = 0;

    for (int i = 0; i < g_font_count; i++)
        if (g_fonts[i].key == key) {
            fd = g_fonts[i].fd;
            break;
        }

    if (!fd) {
        fd = pango_font_description_new();
        pango_font_description_set_family(fd, g_font_family);
        pango_font_description_set_absolute_size(fd, size * PANGO_SCALE);
        pango_font_description_set_weight(fd, (PangoWeight)weight);

        if (g_font_count < FONT_CACHE) {
            g_fonts[g_font_count].key = key;
            g_fonts[g_font_count].fd = fd;
            g_font_count++;
        } else {
            transient = 1;     /* layout copies the description */
        }
    }

    pango_layout_set_font_description(l, fd);
    if (transient)
        pango_font_description_free(fd);
}

static void font_cache_clear(void)
{
    for (int i = 0; i < g_font_count; i++)
        pango_font_description_free(g_fonts[i].fd);
    g_font_count = 0;
}

/* Shared, world-writable interface font written by jtsettings. Accepts
 * "font=", "font_family=" or a bare family name. Returns 1 when a family was
 * found and applied. */
#define FONTS_SYSTEM_CONF "/etc/jt/fonts.conf"

static int fonts_config_load(void)
{
    FILE *f = fopen(FONTS_SYSTEM_CONF, "r");
    if (!f) return 0;

    char line[256];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        char *end = s + strlen(s);
        while (end > s && (end[-1] == '\n' || end[-1] == '\r' ||
                           end[-1] == ' ' || end[-1] == '\t')) {
            *--end = '\0';
        }
        if (!*s || *s == '#') continue;

        char *eq = strchr(s, '=');
        char *key = "";
        char *value = s;
        if (eq) {
            *eq = '\0';
            key = s;
            value = eq + 1;
            char *key_end = key + strlen(key);
            while (key_end > key && (key_end[-1] == ' ' ||
                                     key_end[-1] == '\t')) {
                *--key_end = '\0';
            }
            while (*value == ' ' || *value == '\t') value++;
        }
        if (!*value) continue;
        if (!*key || !strcasecmp(key, "font") ||
            !strcasecmp(key, "font_family")) {
            snprintf(g_font_family, sizeof g_font_family, "%s", value);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

static PangoLayout *layout_make(cairo_t *cr, const char *text,
                                double size, int weight, double spacing)
{
    PangoLayout *l = pango_cairo_create_layout(cr);
    font_antialias_off(l);
    font_apply(l, size, weight);
    pango_layout_set_text(l, text, -1);

    if (spacing > 0.0) {
        PangoAttrList *attrs = pango_attr_list_new();
        pango_attr_list_insert(attrs,
            pango_attr_letter_spacing_new((int)lround(spacing * PANGO_SCALE)));
        pango_layout_set_attributes(l, attrs);
        pango_attr_list_unref(attrs);
    }
    return l;
}

static double text_width(cairo_t *cr, const char *text, double size,
                         int weight, double spacing)
{
    if (!text || !*text)
        return 0.0;
    PangoLayout *l = layout_make(cr, text, size, weight, spacing);
    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);
    double w = logical.width;
    g_object_unref(l);
    return w;
}

static double text_draw(cairo_t *cr, const char *text, double size, int weight,
                        unsigned hex, double alpha, double x, double y,
                        int align, double spacing)
{
    if (!text || !*text)
        return 0.0;

    PangoLayout *l = layout_make(cr, text, size, weight, spacing);
    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);

    double w = logical.width;
    if (align == ALIGN_CENTER)
        x -= w / 2.0;
    else if (align == ALIGN_RIGHT)
        x -= w;

    cairo_move_to(cr, x, y);
    rgba(cr, hex, alpha);
    pango_cairo_show_layout(cr, l);
    g_object_unref(l);
    return w;
}

/* ------------------------------------------------------------------ */
/*  State                                                              */
/* ------------------------------------------------------------------ */

typedef enum { TAB_WIFI = 0, TAB_BLUETOOTH = 1 } Tab;

enum {
    WIFI_ACTION_NONE = 0,
    WIFI_ACTION_DISCONNECT,
    WIFI_ACTION_FORGET,
    WIFI_ACTION_ACTIVATE,

    BT_ACTION_NONE = 0,
    BT_ACTION_DISCONNECT = 11,
    BT_ACTION_FORGET,
    BT_ACTION_CONNECT,
    BT_ACTION_PAIR,
    BT_ACTION_TRUST
};

/* A PAIR click on a Nearby row chains these BlueZ calls in order. */
typedef enum {
    BT_PAIR_PHASE_PAIR = 0,
    BT_PAIR_PHASE_TRUST,
    BT_PAIR_PHASE_CONNECT
} BtPairPhase;

/* What the BlueZ agent is currently asking the user about. */
typedef enum {
    PAIR_MODAL_NONE = 0,
    PAIR_MODAL_PIN,           /* RequestPinCode  — user types a PIN */
    PAIR_MODAL_PASSKEY,       /* RequestPasskey  — user types a passkey */
    PAIR_MODAL_CONFIRM,       /* RequestConfirmation — yes/no */
    PAIR_MODAL_DISPLAY_PIN,   /* DisplayPinCode  — show code, acknowledge */
    PAIR_MODAL_DISPLAY_PASSKEY,/* DisplayPasskey  — show code, acknowledge */
    PAIR_MODAL_AUTHORIZE,     /* RequestAuthorization — allow this device */
    PAIR_MODAL_SERVICE        /* AuthorizeService — trust device + allow */
} PairModalKind;

typedef enum {
    DEV_GENERIC = 0,
    DEV_HEADPHONES,
    DEV_EARBUDS,
    DEV_MOUSE,
    DEV_KEYBOARD,
    DEV_GAMEPAD
} DevKind;

typedef struct {
    char ssid[96];          /* display form (nm_utils_ssid_to_utf8) */
    guint8 ssid_raw[32];    /* actual SSID bytes, for connecting */
    gsize ssid_len;
    int signal;
    char security[32];
    int connected;
    int saved;
    char profile[96];
    char uuid[64];
    char ap_path[128];
} WifiNet;

typedef struct {
    char name[96];
    char ssid[96];
    char uuid[64];
    int active;
} SavedWifi;

typedef struct BtOp BtOp;

typedef struct {
    char path[128];         /* /org/bluez/hciN */
    char id[32];            /* hciN */
    char address[24];       /* Adapter1.Address */
    char name[96];          /* Adapter1 Alias / Name */
    int powered;
    int discoverable;
    int discovering;
} BtAdapter;

typedef struct {
    char name[96];
    char mac[24];
    char addr_type[16];     /* BlueZ AddressType: public / random */
    char path[128];         /* BlueZ Device1 object path */
    char adapter_path[128]; /* parent Adapter1 object path */
    char adapter_address[24]; /* Adapter1.Address, stable across hci renumbering */
    DevKind kind;
    int connected;
    int trusted;
} BtDev;

/* Devices the user has paired/connected here and should come back after a
 * reboot. Keyed by adapter address, not hciN, so dongle order changes do not
 * break the entry. */
typedef struct {
    char adapter[24];
    char mac[24];
} BtAuto;

typedef struct {
    double t;       /* wall clock, used by timed UI actions */
    double deco_t;  /* decorative animation clock */

    int ambient_skip; /* omit animated decoration while caching the base */
    int base_skip_list; /* omit the list rows while caching the base: they
                         * are redrawn over the cached frame every paint so
                         * scrolling can reuse it */

    int wifi_on;
    int bt_on;
    double wifi_k;
    double bt_k;
    double tab_mix;
    int tab;

    int wifi_connected;
    char ssid[96];
    char ip[64];
    int signal;
    char security[32];
    char wifi_profile[96];
    char wifi_uuid[64];
    WifiNet nets[MAX_NETS];
    int net_count;
    SavedWifi saved[MAX_SAVED];
    int saved_count;
    int wifi_scanning;      /* an NM scan request is in flight */
    double wifi_scan_anim_until;  /* keep the spinner up at least this long */

    double list_scroll;           /* animated list offset, in pixels */
    double list_scroll_target;    /* where wheel/touch input wants it */

    int wifi_action_kind;   /* 0 none, 1 disconnect, 2 forget, 3 activate */
    int wifi_action_row;
    char wifi_action_ssid[96];
    char wifi_msg[160];
    double wifi_msg_t;
    int wifi_msg_ok;

    /* Every Adapter1 BlueZ exposes. The selected adapter is mirrored into the
     * bt_* fields below so the actions/calls can stay adapter-agnostic. */
    BtAdapter adapters[MAX_BT_ADAPTERS];
    int adapter_count;
    int adapter_sel;                /* index into adapters[], -1 when none */
    char adapter_sel_path[128];     /* stable key across refreshes */

    char bt_name[96];
    char bt_adapter_id[32];         /* hciX, from the real BlueZ object path */
    char bt_adapter_path[128];
    int bt_discoverable;
    BtDev bt[MAX_BT];
    int bt_count;
    int bt_paired_total;
    BtDev bt_found[MAX_BT_FOUND];   /* nearby, unconnected devices while scanning */
    int bt_found_count;
    int bt_found_hold;              /* keep the snapshot during a BlueZ handoff */
    double bt_found_hold_until;     /* short grace after the call returns */
    int bt_discovering;
    int bt_discovery_pending; /* our StartDiscovery call is still in flight */
    int bt_discovery_stopping; /* our StopDiscovery call is still in flight */
    int bt_power_pending;     /* our Powered write is still in flight */
    int bt_discoverable_pending; /* our Discoverable write is still in flight */
    int bt_action_kind;
    int bt_action_row;
    char bt_msg[160];
    double bt_msg_t;
    int bt_msg_ok;

    /* Set by the interactive client so it can change live Bluetooth state. */
    int allow_mutation;

    int hover_nav;       /* -1 none, 0 Wi-Fi, 1 Bluetooth */
    int hover_toggle;
    int hover_scan;
    int hover_pair;
    int hover_enable;
    int hover_bt_discoverable;
    int hover_bt_adapter;       /* hero ADAPTER stat */
    int hover_bt_adapter_card;  /* bottom adapter card */
    int hover_row;       /* -1 none, otherwise visible row */
    int hover_row_action;     /* 0 none, 1 disconnect, 2 forget */
    int hover_row_action_idx; /* row containing the hovered action */
    int press_toggle;

    /* Wi-Fi connection dialog */
    int connect_open;
    int connect_idx;
    int connect_secure;
    int connect_busy;
    int connect_focus;
    char connect_ssid[96];
    guint8 connect_ssid_raw[32];
    gsize connect_ssid_len;
    char connect_pass[128];
    char connect_security[32];
    char connect_msg[160];
    double connect_caret_t;
    int hover_connect_field;
    int hover_connect_cancel;
    int hover_connect_submit;

    /* Bluetooth pairing dialog (driven by the BlueZ Agent1 calls) */
    int pair_open;
    PairModalKind pair_kind;
    char pair_device[96];
    char pair_code[32];
    char pair_entry[32];
    char pair_msg[160];
    double pair_caret_t;
    int hover_pair_field;
    int hover_pair_cancel;
    int hover_pair_confirm;

    /* Bluetooth adapter picker */
    int bt_picker_open;
    int bt_picker_from_card;
    int bt_picker_item;        /* effective highlight, -1 none */
    int bt_picker_key_item;    /* keyboard selection, independent of pointer */

    double ptr_x;
    double ptr_y;
} Ui;

/* Forward declarations shared by the drawing code, the input handlers, and
 * the BlueZ pairing agent (all defined later in this file). */
struct App;
typedef struct BtAgentTrustOp BtAgentTrustOp;
static void mark_dirty(struct App *a);
static int update_hover(struct App *a);
static void update_cursor(struct App *a);
static void paint_pair_modal(cairo_t *cr, Ui *u);
static void paint_pair_caret(cairo_t *cr, Ui *u);
static void bt_agent_cancel(struct App *a);
static void bt_agent_trust_abandon(struct App *a);
static void bt_agent_close_display(struct App *a);
static void bt_agent_maybe_close_display(struct App *a, const char *signal,
                                         const char *path, GVariant *params);
static void bt_agent_request_default(struct App *a);
static void bt_agent_register(struct App *a);
static void bt_agent_unregister(struct App *a);
static void stop_bt_discovery(struct App *a);

/* ------------------------------------------------------------------ */
/*  Drawing primitives                                                 */
/* ------------------------------------------------------------------ */

/* ---- dithered gradients ---------------------------------------------- */

/* The window background gradient (C_BG_TOP -> C_BG by t=0.55, then almost
 * flat) spans only a few distinct 8-bit values per channel over the top
 * half of the window, and wl_shm buffers are 8-bit, so a plain Cairo
 * gradient quantizes into tall horizontal bands with hard edges between
 * them (the accent glows band into concentric rings the same way). Extra
 * Cairo colour stops cannot fix this: the destination is still 8-bit.
 *
 * Ordered (Bayer) dithering can: add a <1 LSB threshold that varies per
 * pixel before quantizing, and neighbouring pixels split between the two
 * adjacent values in proportion to the ideal (sub-LSB) colour. The eye
 * averages the +-1 LSB grain back to the intended colour, so the ramp
 * reads as smooth instead of striped. The threshold is shared by all
 * channels of a pixel, so the grain is neutral rather than coloured. */
static const unsigned char bayer8[64] = {
     0, 32,  8, 40,  2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44,  4, 36, 14, 46,  6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47,  7, 39, 13, 45,  5, 37,
    63, 31, 55, 23, 61, 29, 53, 21
};

/* Fill an opaque ARGB32 surface (in device pixels) with a vertical,
 * dithered gradient from top to bottom, with an optional mid stop at
 * t=0.55 (pass 0xFFFFFFFF for a plain two-stop ramp). Written straight
 * into the pixel data: a gradient row depends only on its threshold
 * pattern, so each row is just 8 precomputed pixels repeated across. */
static void bg_gradient_fill(cairo_surface_t *surf, int w, int h,
                             unsigned top, unsigned mid, unsigned bottom)
{
    if (!surf || w <= 0 || h <= 0) return;
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) return;
    cairo_surface_flush(surf);
    unsigned char *data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    if (!data || stride < w * 4) return;

    int tr = (int)((top >> 16) & 0xFF), tg = (int)((top >> 8) & 0xFF);
    int tb = (int)(top & 0xFF);
    int mr = 0, mg = 0, mb = 0;
    int has_mid = mid != 0xFFFFFFFFu;
    if (has_mid) {
        mr = (int)((mid >> 16) & 0xFF); mg = (int)((mid >> 8) & 0xFF);
        mb = (int)(mid & 0xFF);
    }
    int br = (int)((bottom >> 16) & 0xFF), bgc = (int)((bottom >> 8) & 0xFF);
    int bb = (int)(bottom & 0xFF);

    for (int y = 0; y < h; y++) {
        double t = ((double)y + 0.5) / (double)h;
        int sr, sg, sb, er, eg, eb;
        double u;
        if (has_mid && t < 0.55) {
            sr = tr; sg = tg; sb = tb; er = mr; eg = mg; eb = mb;
            u = t / 0.55;
        } else if (has_mid) {
            sr = mr; sg = mg; sb = mb; er = br; eg = bgc; eb = bb;
            u = (t - 0.55) / 0.45;
        } else {
            sr = tr; sg = tg; sb = tb; er = br; eg = bgc; eb = bb;
            u = t;
        }
        /* Ideal colour for this row, scaled by 64 (the Bayer range). */
        int r64 = (int)lround((sr + (er - sr) * u) * 64.0);
        int g64 = (int)lround((sg + (eg - sg) * u) * 64.0);
        int b64 = (int)lround((sb + (eb - sb) * u) * 64.0);
        const unsigned char *brow = &bayer8[(y & 7) << 3];
        uint32_t px[8];
        for (int i = 0; i < 8; i++) {
            int thr = brow[i];
            uint32_t r = (uint32_t)((r64 + thr) >> 6);
            uint32_t g = (uint32_t)((g64 + thr) >> 6);
            uint32_t b = (uint32_t)((b64 + thr) >> 6);
            px[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
        uint32_t *row = (uint32_t *)(data + (size_t)y * (size_t)stride);
        for (int x = 0; x < w; x++)
            row[x] = px[x & 7];
    }
    cairo_surface_mark_dirty(surf);
}

/* A full-window radial gradient is very expensive for Cairo to rasterize.
 * Pre-render each glow colour once into a small sprite and paint that scaled;
 * the glows are smooth and low-alpha, so bilinear scaling is visually
 * identical. */
#define GLOW_SIZE 256
#define GLOW_CACHE 8

static struct {
    unsigned hex;
    cairo_surface_t *surf;
} g_glows[GLOW_CACHE];
static int g_glow_count;

/* Radial glow rendered pixel-by-pixel with the same Bayer dithering as
 * bg_gradient_fill(): painted with a low alpha via cairo_paint_with_alpha()
 * over the (near-black) background, a plain Cairo radial gradient would
 * ring into visible concentric bands. The falloff reproduces the old
 * Cairo radial pattern: opaque at the centre, piecewise-linear to 0.32
 * at t=0.55 and to 0 at the outer radius. */
static cairo_surface_t *glow_make(unsigned hex)
{
    cairo_surface_t *s = cairo_image_surface_create(
        CAIRO_FORMAT_ARGB32, GLOW_SIZE, GLOW_SIZE);
    if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) return s;
    cairo_surface_flush(s);
    unsigned char *data = cairo_image_surface_get_data(s);
    int stride = cairo_image_surface_get_stride(s);
    if (!data || stride < GLOW_SIZE * 4) return s;

    double c = GLOW_SIZE / 2.0;
    int sr = (int)((hex >> 16) & 0xFF), sg = (int)((hex >> 8) & 0xFF);
    int sb = (int)(hex & 0xFF);

    for (int y = 0; y < GLOW_SIZE; y++) {
        double dy = (y + 0.5) - c;
        const unsigned char *brow = &bayer8[(y & 7) << 3];
        uint32_t *row = (uint32_t *)(data + (size_t)y * (size_t)stride);
        for (int x = 0; x < GLOW_SIZE; x++) {
            double dx = (x + 0.5) - c;
            double t = hypot(dx, dy) / c;
            if (t > 1.0) t = 1.0;
            double a = t < 0.55 ? 1.0 + (0.32 - 1.0) * (t / 0.55)
                                : 0.32 * (1.0 - (t - 0.55) / 0.45);
            if (a <= 0.0) {
                row[x] = 0;
                continue;
            }
            /* <1 LSB Bayer threshold, shared by alpha and colour so the
             * premultiplied result stays valid (channel <= alpha). */
            double thr = brow[x & 7] / 64.0;
            uint32_t qa = (uint32_t)(a * 255.0 + thr);
            uint32_t qr = (uint32_t)(sr * a + thr);
            uint32_t qg = (uint32_t)(sg * a + thr);
            uint32_t qb = (uint32_t)(sb * a + thr);
            if (qa > 255u) qa = 255u;
            if (qr > qa) qr = qa;
            if (qg > qa) qg = qa;
            if (qb > qa) qb = qa;
            row[x] = (qa << 24) | (qr << 16) | (qg << 8) | qb;
        }
    }
    cairo_surface_mark_dirty(s);
    return s;
}

static cairo_surface_t *glow_get(unsigned hex)
{
    for (int i = 0; i < g_glow_count; i++)
        if (g_glows[i].hex == hex)
            return g_glows[i].surf;

    if (g_glow_count >= GLOW_CACHE) {
        for (int i = 0; i < g_glow_count; i++)
            cairo_surface_destroy(g_glows[i].surf);
        g_glow_count = 0;
    }

    cairo_surface_t *s = glow_make(hex);
    g_glows[g_glow_count].hex = hex;
    g_glows[g_glow_count].surf = s;
    g_glow_count++;
    return s;
}

static void soft_glow(cairo_t *cr, double cx, double cy, double radius,
                      unsigned hex, double alpha)
{
    if (alpha <= 0.0 || radius <= 0.0)
        return;
    cairo_surface_t *s = glow_get(hex);
    double k = (2.0 * radius) / GLOW_SIZE;
    cairo_save(cr);
    cairo_translate(cr, cx - radius, cy - radius);
    cairo_scale(cr, k, k);
    cairo_set_source_surface(cr, s, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint_with_alpha(cr, alpha);
    cairo_restore(cr);
}

static void line(cairo_t *cr, double x1, double y1, double x2, double y2,
                 double width, unsigned hex, double alpha)
{
    cairo_set_line_width(cr, width);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    rgba(cr, hex, alpha);
    cairo_move_to(cr, x1, y1);
    cairo_line_to(cr, x2, y2);
    cairo_stroke(cr);
}

static void dot(cairo_t *cr, double cx, double cy, double r,
                unsigned hex, double alpha)
{
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r, 0, 2.0 * PI);
    rgba(cr, hex, alpha);
    cairo_fill(cr);
}

static void ring(cairo_t *cr, double cx, double cy, double r,
                 double width, unsigned hex, double alpha)
{
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r, 0, 2.0 * PI);
    cairo_set_line_width(cr, width);
    rgba(cr, hex, alpha);
    cairo_stroke(cr);
}

static void wifi_glyph(cairo_t *cr, double cx, double cy, double sz,
                       unsigned hex, double alpha, double t, int pulse)
{
    double dot_y = cy + sz * 0.27;
    double lw = fmax(1.3, sz * 0.055);
    double radii[3] = { sz * 0.20, sz * 0.36, sz * 0.52 };

    cairo_new_path(cr);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    rgba(cr, hex, alpha);
    cairo_set_line_width(cr, lw);
    for (int i = 0; i < 3; i++) {
        cairo_arc(cr, cx, dot_y, radii[i], -PI * 0.75, -PI * 0.25);
        cairo_stroke(cr);
    }
    dot(cr, cx, dot_y, fmax(1.2, sz * 0.047), hex, alpha);

    if (pulse && alpha > 0.05) {
        double ph = fmod(t * 0.52, 1.0);
        cairo_arc(cr, cx, dot_y, sz * 0.52 + ph * sz * 0.18,
                  -PI * 0.75, -PI * 0.25);
        cairo_set_line_width(cr, lw * 0.75);
        rgba(cr, hex, alpha * 0.25 * (1.0 - ph));
        cairo_stroke(cr);
    }
}

static void bt_glyph(cairo_t *cr, double cx, double cy, double sz,
                     unsigned hex, double alpha, double t, int pulse)
{
    double h = sz * 0.92;
    double hw = sz * 0.30;
    double top = cy - h / 2.0;
    double bot = cy + h / 2.0;
    double lw = fmax(1.3, sz * 0.085);

    cairo_set_line_width(cr, lw);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    rgba(cr, hex, alpha);

    cairo_move_to(cr, cx, top);
    cairo_line_to(cr, cx, bot);

    cairo_move_to(cr, cx, top);
    cairo_line_to(cr, cx + hw, top + h * 0.25);
    cairo_line_to(cr, cx - hw, top + h * 0.50);
    cairo_line_to(cr, cx, bot);

    cairo_move_to(cr, cx, bot);
    cairo_line_to(cr, cx + hw, bot - h * 0.25);
    cairo_line_to(cr, cx - hw, top + h * 0.50);
    cairo_line_to(cr, cx, top);
    cairo_stroke(cr);

    if (pulse && alpha > 0.05) {
        double ph = fmod(t * 0.42, 1.0);
        ring(cr, cx, cy, h * 0.56 + ph * sz * 0.15, lw * 0.45,
             hex, alpha * 0.16 * (1.0 - ph));
    }
}

static void signal_bars(cairo_t *cr, double x, double base_y, int level,
                        unsigned hex, double alpha)
{
    double bw = 3.0;
    double gap = 2.6;
    double hs[4] = { 5.0, 9.0, 13.0, 17.0 };

    for (int i = 0; i < 4; i++) {
        double by = base_y - hs[i];
        rounded_rect(cr, x + i * (bw + gap), by, bw, hs[i], 1.2);
        if (i < level)
            rgba(cr, hex, alpha);
        else
            rgba(cr, C_TRACK, 0.95);
        cairo_fill(cr);
    }
}

static int signal_level(int pct)
{
    if (pct >= 75) return 4;
    if (pct >= 50) return 3;
    if (pct >= 25) return 2;
    if (pct > 0)   return 1;
    return 0;
}

static void lock_glyph(cairo_t *cr, double cx, double cy, double s,
                       unsigned hex, double alpha)
{
    cairo_new_path(cr);
    cairo_set_line_width(cr, fmax(1.1, s * 0.11));
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    rgba(cr, hex, alpha);
    cairo_arc(cr, cx, cy - s * 0.10, s * 0.25, PI, 2.0 * PI);
    cairo_stroke(cr);
    rounded_rect(cr, cx - s * 0.35, cy - s * 0.02,
                 s * 0.70, s * 0.50, s * 0.10);
    cairo_fill(cr);
}

static void plus_icon(cairo_t *cr, double cx, double cy, double s,
                      unsigned hex, double alpha)
{
    line(cr, cx - s / 2.0, cy, cx + s / 2.0, cy, 1.4, hex, alpha);
    line(cr, cx, cy - s / 2.0, cx, cy + s / 2.0, 1.4, hex, alpha);
}

/* Static Wi-Fi icon: concentric rings and a center dot, no moving sweep. */
static void radar_icon(cairo_t *cr, double cx, double cy, double s,
                       unsigned hex, double alpha)
{
    cairo_new_path(cr);
    cairo_set_line_width(cr, 1.3);
    rgba(cr, hex, alpha * 0.85);
    cairo_arc(cr, cx, cy, s * 0.72, 0, 2.0 * PI);
    cairo_stroke(cr);
    cairo_arc(cr, cx, cy, s * 0.36, 0, 2.0 * PI);
    cairo_stroke(cr);
    dot(cr, cx, cy, 1.4, hex, alpha);
}

/* The rotating sweep is only shown while a scan is actually running. */
static void radar_sweep(cairo_t *cr, double cx, double cy, double s,
                        double alpha, double t)
{
    double a = t * 2.2;
    line(cr, cx, cy, cx + cos(a) * s * 0.70, cy + sin(a) * s * 0.70,
         1.2, C_ACCENT, alpha * 0.85);
}

static void device_glyph(cairo_t *cr, DevKind kind, double cx, double cy,
                         double s, unsigned hex, double alpha)
{
    cairo_new_path(cr);
    cairo_set_line_width(cr, fmax(1.2, s * 0.085));
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    rgba(cr, hex, alpha);

    switch (kind) {
    case DEV_HEADPHONES:
        cairo_arc(cr, cx, cy + s * 0.06, s * 0.40, PI, 2.0 * PI);
        cairo_stroke(cr);
        rounded_rect(cr, cx - s * 0.48, cy + s * 0.02,
                     s * 0.20, s * 0.38, s * 0.09);
        cairo_fill(cr);
        rounded_rect(cr, cx + s * 0.28, cy + s * 0.02,
                     s * 0.20, s * 0.38, s * 0.09);
        cairo_fill(cr);
        break;

    case DEV_EARBUDS:
        ring(cr, cx - s * 0.24, cy - s * 0.18, s * 0.16, s * 0.10,
             hex, alpha);
        ring(cr, cx + s * 0.24, cy - s * 0.18, s * 0.16, s * 0.10,
             hex, alpha);
        line(cr, cx - s * 0.24, cy + s * 0.00,
             cx - s * 0.18, cy + s * 0.40, s * 0.12, hex, alpha);
        line(cr, cx + s * 0.24, cy + s * 0.00,
             cx + s * 0.18, cy + s * 0.40, s * 0.12, hex, alpha);
        break;

    case DEV_MOUSE:
        rounded_rect(cr, cx - s * 0.26, cy - s * 0.44,
                     s * 0.52, s * 0.88, s * 0.26);
        rgba(cr, hex, alpha);
        cairo_stroke(cr);
        line(cr, cx, cy - s * 0.30, cx, cy + s * 0.02,
             fmax(1.0, s * 0.07), hex, alpha * 0.8);
        break;

    case DEV_KEYBOARD:
        rounded_rect(cr, cx - s * 0.48, cy - s * 0.26,
                     s * 0.96, s * 0.54, s * 0.09);
        rgba(cr, hex, alpha);
        cairo_stroke(cr);
        for (int r = 0; r < 2; r++)
            for (int c = 0; c < 4; c++)
                dot(cr, cx - s * 0.31 + c * s * 0.20,
                    cy - s * 0.11 + r * s * 0.20,
                    s * 0.035, hex, alpha * 0.85);
        break;

    case DEV_GAMEPAD:
        rounded_rect(cr, cx - s * 0.48, cy - s * 0.28,
                     s * 0.96, s * 0.56, s * 0.24);
        rgba(cr, hex, alpha);
        cairo_stroke(cr);
        line(cr, cx - s * 0.30, cy, cx - s * 0.14, cy,
             fmax(1.0, s * 0.07), hex, alpha);
        line(cr, cx - s * 0.22, cy - s * 0.08, cx - s * 0.22, cy + s * 0.08,
             fmax(1.0, s * 0.07), hex, alpha);
        dot(cr, cx + s * 0.24, cy - s * 0.06, s * 0.055, hex, alpha);
        dot(cr, cx + s * 0.34, cy + s * 0.08, s * 0.055, hex, alpha);
        break;

    default:
        bt_glyph(cr, cx, cy, s * 0.82, hex, alpha, 0.0, 0);
        break;
    }
}

/* ------------------------------------------------------------------ */
/*  Window chrome and sidebar                                          */
/* ------------------------------------------------------------------ */

static void paint_dust(cairo_t *cr, Ui *u)
{
    for (int i = 0; i < 28; i++) {
        double x = fmod(i * 73.0 + 17.0 + u->deco_t * (2.0 + (i % 3) * 0.4) +
                        sin(u->deco_t * 0.11 + i) * 10.0, WIN_W);
        double y = fmod(i * 131.0 + 31.0 + WIN_H * 2.0 -
                        u->deco_t * (1.1 + (i % 4) * 0.3) +
                        cos(u->deco_t * 0.08 + i * 1.3) * 8.0, WIN_H);
        double a = 0.016 + 0.022 * ((i % 5) / 4.0);
        dot(cr, x, y, 0.6 + (i % 3) * 0.35, C_FG, a);
    }
}

static void paint_window_base(cairo_t *cr, Ui *u)
{
    /* Dithered window background (see bg_gradient_fill): this ramp spans
     * only a few 8-bit levels and reaches C_BG already by t=0.55, so a
     * plain Cairo gradient bands into hard stripes. Written into the
     * target surface directly; both render paths (the live window buffer
     * and the cached base layer) target a full-window device surface.
     * The old bottom stop (0.012, 0.012, 0.014) is 0x030304 in 8-bit. */
    {
        cairo_surface_t *target = cairo_get_target(cr);
        bg_gradient_fill(target, cairo_image_surface_get_width(target),
                         cairo_image_surface_get_height(target),
                         C_BG_TOP, C_BG, 0x030304);
    }

    cairo_save(cr);
    cairo_rectangle(cr, 0, 0, WIN_W, WIN_H);
    cairo_clip(cr);

    double px = (u->ptr_x / WIN_W - 0.5) * 28.0;
    double on = (u->wifi_k * (1.0 - u->tab_mix) + u->bt_k * u->tab_mix);
    soft_glow(cr, CONTENT_X + 118.0 + px, HERO_Y + 82.0, 300.0,
              C_ACCENT, 0.028 + on * 0.024);
    soft_glow(cr, WIN_W - 130.0 - px * 0.5, WIN_H - 40.0, 260.0,
              C_FG, 0.018);
    soft_glow(cr, SIDEBAR_X + SIDEBAR_W / 2.0, 490.0, 170.0,
              C_ACCENT, 0.018);
    if (!u->ambient_skip)
        paint_dust(cr, u);
}

static void keycap(cairo_t *cr, double x, double y, double w,
                   const char *label)
{
    rounded_rect(cr, x, y, w, 19.0, 5.0);
    rgba(cr, C_CARD_HI, 0.95);
    cairo_fill(cr);
    rounded_rect(cr, x, y, w, 19.0, 5.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.55);
    cairo_stroke(cr);
    text_draw(cr, label, 7.4, 600, C_DIM, 0.9, x + w / 2.0, y + 5.2,
              ALIGN_CENTER, 0.5);
}

static void nav_item(cairo_t *cr, Ui *u, int tab, double y,
                     const char *label, int on)
{
    const double x = 26.0;
    const double w = 176.0;
    const double h = 46.0;
    int active = (u->tab == tab);
    int hover = (u->hover_nav == tab);

    rounded_rect(cr, x, y, w, h, 9.0);
    if (active) {
        rgba(cr, C_ACCENT, 0.085);
        cairo_fill_preserve(cr);
        rounded_rect(cr, x, y, w, h, 9.0);
        cairo_set_line_width(cr, 1.0);
        rgba(cr, C_ACCENT, 0.28);
        cairo_stroke(cr);
        rounded_rect(cr, x, y + 9.0, 2.5, 28.0, 1.2);
        rgba(cr, C_ACCENT, 0.9);
        cairo_fill(cr);
    } else {
        rgba(cr, hover ? C_FG : C_FG, hover ? 0.045 : 0.012);
        cairo_fill(cr);
        if (hover) {
            rounded_rect(cr, x, y, w, h, 9.0);
            cairo_set_line_width(cr, 1.0);
            rgba(cr, C_BORDER, 0.45);
            cairo_stroke(cr);
        }
    }

    unsigned icon_col = active ? C_ACCENT : C_DIM;
    double icon_a = active ? 0.95 : (hover ? 0.8 : 0.6);
    if (tab == TAB_WIFI)
        wifi_glyph(cr, x + 26.0, y + 21.0, 30.0, icon_col, icon_a,
                   u->deco_t, 0);
    else
        bt_glyph(cr, x + 26.0, y + 23.0, 23.0, icon_col, icon_a,
                 u->deco_t, 0);

    text_draw(cr, label, 11.5, active ? 600 : 500,
              active ? C_FG : C_DIM, active ? 0.97 : 0.82,
              x + 48.0, y + 13.0, ALIGN_LEFT, 0.15);

    dot(cr, x + w - 18.0, y + h / 2.0, 3.0,
        on ? C_GREEN : C_FAINT, on ? 0.9 : 0.55);
}

static void paint_brand_bars(cairo_t *cr, Ui *u)
{
    double base = 49.0;
    for (int i = 0; i < 4; i++) {
        double hs = 9.0 + 9.0 * fabs(sin(u->deco_t * 1.15 + i * 0.82));
        if (i == 1) hs += 3.0;
        if (i == 3) hs += 2.0;
        rounded_rect(cr, 32.0 + i * 6.0, base - hs, 3.2, hs, 1.6);
        rgba(cr, C_ACCENT, 0.72 + i * 0.065);
        cairo_fill(cr);
    }
}

static void paint_ornament_dots(cairo_t *cr, Ui *u)
{
    const double ox = SIDEBAR_X + SIDEBAR_W / 2.0;
    const double oy = SIDEBAR_Y + SIDEBAR_H - 91.0;
    double a1 = u->deco_t * 0.32;
    double a2 = a1 + PI;
    dot(cr, ox + cos(a1) * 38.0, oy + sin(a1) * 38.0, 2.0, C_FG, 0.45);
    dot(cr, ox + cos(a2) * 29.0, oy + sin(a2) * 29.0, 1.5, C_ACCENT, 0.55);
}

static void paint_sidebar(cairo_t *cr, Ui *u)
{
    rounded_rect(cr, SIDEBAR_X, SIDEBAR_Y, SIDEBAR_W, SIDEBAR_H, 13.0);
    cairo_pattern_t *p = cairo_pattern_create_linear(
        SIDEBAR_X, SIDEBAR_Y, SIDEBAR_X, SIDEBAR_Y + SIDEBAR_H);
    cairo_pattern_add_color_stop_rgba(p, 0.0, 0.052, 0.055, 0.060, 0.96);
    cairo_pattern_add_color_stop_rgba(p, 0.55, 0.031, 0.033, 0.036, 0.94);
    cairo_pattern_add_color_stop_rgba(p, 1.0, 0.018, 0.019, 0.021, 0.94);
    cairo_set_source(cr, p);
    cairo_fill_preserve(cr);
    cairo_pattern_destroy(p);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.55);
    cairo_stroke(cr);

    rounded_rect(cr, SIDEBAR_X + 1.0, SIDEBAR_Y + 1.0,
                 SIDEBAR_W - 2.0, SIDEBAR_H - 2.0, 12.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_FG, 0.025);
    cairo_stroke(cr);

    /* brand ---------------------------------------------------------- */
    if (!u->ambient_skip)
        paint_brand_bars(cr, u);
    text_draw(cr, "JTLab", 15.0, 700, C_FG, 0.98,
              60.0, 25.0, ALIGN_LEFT, 0.0);
    text_draw(cr, "NETWORKS", 8.0, 600, C_ACCENT, 0.75,
              60.0, 45.0, ALIGN_LEFT, 1.65);

    line(cr, 28.0, 78.0, 200.0, 78.0, 1.0, C_BORDER, 0.42);

    text_draw(cr, "RADIO", 8.1, 600, C_FAINT, 0.9,
              32.0, 96.0, ALIGN_LEFT, 1.5);
    nav_item(cr, u, TAB_WIFI, 114.0, "Wi-Fi", u->wifi_on);
    nav_item(cr, u, TAB_BLUETOOTH, 168.0, "Bluetooth", u->bt_on);

    /* radio status --------------------------------------------------- */
    text_draw(cr, "STATUS", 8.1, 600, C_FAINT, 0.9,
              32.0, 230.0, ALIGN_LEFT, 1.5);

    rounded_rect(cr, 26.0, 248.0, 176.0, 86.0, 10.0);
    cairo_set_source_rgba(cr, 0.020, 0.022, 0.025, 0.9);
    cairo_fill_preserve(cr);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.38);
    cairo_stroke(cr);

    dot(cr, 40.0, 269.0, 3.2, u->wifi_on ? C_GREEN : C_FAINT,
        u->wifi_on ? 0.9 : 0.55);
    text_draw(cr, "Wi-Fi", 9.6, 500, C_DIM, 0.9,
              52.0, 261.0, ALIGN_LEFT, 0.1);
    text_draw(cr, u->wifi_on ? "ON" : "OFF", 8.4, 600,
              u->wifi_on ? C_GREEN : C_FAINT, u->wifi_on ? 0.9 : 0.72,
              190.0, 262.0, ALIGN_RIGHT, 1.2);

    line(cr, 38.0, 285.0, 190.0, 285.0, 1.0, C_BORDER, 0.28);

    dot(cr, 40.0, 301.0, 3.2, u->bt_on ? C_GREEN : C_FAINT,
        u->bt_on ? 0.9 : 0.55);
    text_draw(cr, "Bluetooth", 9.6, 500, C_DIM, 0.9,
              52.0, 293.0, ALIGN_LEFT, 0.1);
    text_draw(cr, u->bt_on ? "ON" : "OFF", 8.4, 600,
              u->bt_on ? C_GREEN : C_FAINT, u->bt_on ? 0.9 : 0.72,
              190.0, 294.0, ALIGN_RIGHT, 1.2);

    /* shortcuts ------------------------------------------------------ */
    text_draw(cr, "SHORTCUTS", 8.1, 600, C_FAINT, 0.9,
              32.0, 350.0, ALIGN_LEFT, 1.5);

    keycap(cr, 32.0, 370.0, 38.0, "TAB");
    text_draw(cr, "Switch tab", 9.1, 400, C_DIM, 0.82,
              80.0, 373.0, ALIGN_LEFT, 0.0);

    keycap(cr, 32.0, 398.0, 56.0, "SPACE");
    text_draw(cr, "Toggle radio", 9.1, 400, C_DIM, 0.82,
              98.0, 401.0, ALIGN_LEFT, 0.0);

    keycap(cr, 32.0, 426.0, 32.0, "ESC");
    text_draw(cr, "Close", 9.1, 400, C_DIM, 0.82,
              74.0, 429.0, ALIGN_LEFT, 0.0);

    /* quiet ornament ------------------------------------------------ */
    const double ox = SIDEBAR_X + SIDEBAR_W / 2.0;
    const double oy = SIDEBAR_Y + SIDEBAR_H - 91.0;
    ring(cr, ox, oy, 38.0, 1.0, C_ACCENT, 0.065);
    ring(cr, ox, oy, 29.0, 1.0, C_ACCENT, 0.075);
    ring(cr, ox, oy, 20.0, 1.0, C_ACCENT, 0.085);
    ring(cr, ox, oy, 11.0, 1.0, C_ACCENT, 0.10);
    dot(cr, ox, oy, 2.6, C_ACCENT, 0.65);
    if (!u->ambient_skip)
        paint_ornament_dots(cr, u);

    text_draw(cr, "JTLab Networks", 8.0, 500, C_FAINT, 0.82,
              ox, SIDEBAR_Y + SIDEBAR_H - 36.0, ALIGN_CENTER, 0.9);
    text_draw(cr, "v1.0", 7.2, 500, C_FAINT, 0.55,
              ox, SIDEBAR_Y + SIDEBAR_H - 21.0, ALIGN_CENTER, 0.6);
}

/* ------------------------------------------------------------------ */
/*  Header and controls                                                */
/* ------------------------------------------------------------------ */

static void paint_toggle(cairo_t *cr, Ui *u, double k)
{
    k = clampd(k, 0.0, 1.0);
    int hover = u->hover_toggle;
    double x = TOGGLE_X;
    double y = TOGGLE_Y;
    double w = TOGGLE_W;
    double h = TOGGLE_H;

    if (k > 0.01) {
        soft_glow(cr, x + w / 2.0, y + h / 2.0, 58.0,
                  C_ACCENT, 0.13 * k);
    }

    rounded_rect(cr, x, y, w, h, h / 2.0);
    rgba(cr, C_TRACK, 1.0);
    cairo_fill(cr);

    if (k > 0.005) {
        cairo_save(cr);
        rounded_rect(cr, x, y, w, h, h / 2.0);
        cairo_clip(cr);
        cairo_pattern_t *p = cairo_pattern_create_linear(
            x, y, x + w, y + h);
        cairo_pattern_add_color_stop_rgba(p, 0.0, R_(C_ACCENT_LO),
                                          G_(C_ACCENT_LO), B_(C_ACCENT_LO), k);
        cairo_pattern_add_color_stop_rgba(p, 0.55, R_(C_ACCENT),
                                          G_(C_ACCENT), B_(C_ACCENT), k);
        cairo_pattern_add_color_stop_rgba(p, 1.0, R_(C_ACCENT_HI),
                                          G_(C_ACCENT_HI), B_(C_ACCENT_HI), k);
        cairo_set_source(cr, p);
        cairo_paint(cr);
        cairo_pattern_destroy(p);
        cairo_restore(cr);
    }

    rounded_rect(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, h / 2.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.85);
    cairo_stroke(cr);
    if (k > 0.01) {
        rounded_rect(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, h / 2.0);
        rgba(cr, C_ACCENT_HI, 0.35 * k);
        cairo_stroke(cr);
    }
    if (hover) {
        rounded_rect(cr, x - 1.0, y - 1.0, w + 2.0, h + 2.0, h / 2.0 + 1.0);
        rgba(cr, C_FG, 0.08);
        cairo_stroke(cr);
    }

    double kr = h / 2.0 - 4.0;
    if (u->press_toggle)
        kr *= 0.90;
    double kx = x + h / 2.0 + (w - h) * k;
    double ky = y + h / 2.0;

    cairo_arc(cr, kx, ky + 1.0, kr, 0, 2.0 * PI);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0,
                          0.18 * (1.0 - k) + 0.10);
    cairo_fill(cr);

    cairo_arc(cr, kx, ky, kr, 0, 2.0 * PI);
    rgba(cr, 0xD8D8D8, 1.0 - k * 0.96);
    cairo_fill(cr);
    if (k > 0.001) {
        cairo_arc(cr, kx, ky, kr, 0, 2.0 * PI);
        rgba(cr, C_ON_ACCENT, k);
        cairo_fill(cr);
    }
}

static void paint_header(cairo_t *cr, Ui *u)
{
    double mix = u->tab_mix;

    line(cr, CONTENT_X, 96.0, WIN_W - 24.0, 96.0,
         1.0, C_BORDER, 0.32);

    if (mix < 0.999) {
        text_draw(cr, "Wi-Fi", 26.0, 700, C_FG, 1.0 - mix,
                  CONTENT_X, 26.0 - mix * 5.0, ALIGN_LEFT, 0.0);
        text_draw(cr, "Wireless network control", 9.8, 400, C_DIM,
                  (1.0 - mix) * 0.82, CONTENT_X, 66.0 - mix * 3.0,
                  ALIGN_LEFT, 0.2);
    }
    if (mix > 0.001) {
        text_draw(cr, "Bluetooth", 26.0, 700, C_FG, mix,
                  CONTENT_X, 26.0 + (1.0 - mix) * 5.0, ALIGN_LEFT, 0.0);
        text_draw(cr, "Bluetooth device control", 9.8, 400, C_DIM,
                  mix * 0.82, CONTENT_X, 66.0 + (1.0 - mix) * 3.0,
                  ALIGN_LEFT, 0.2);
    }

    double k = u->wifi_k * (1.0 - mix) + u->bt_k * mix;
    int wifi_side = mix < 0.5;
    int on = wifi_side ? u->wifi_on : u->bt_on;
    if (mix < 0.999)
        text_draw(cr, u->wifi_on ? "RADIO ON" : "RADIO OFF", 8.2, 600,
                  u->wifi_on ? C_ACCENT : C_FAINT,
                  (1.0 - mix) * (u->wifi_on ? 0.92 : 0.8),
                  TOGGLE_X - 12.0, 44.0, ALIGN_RIGHT, 1.25);
    if (mix > 0.001)
        text_draw(cr, u->bt_on ? "RADIO ON" : "RADIO OFF", 8.2, 600,
                  u->bt_on ? C_ACCENT : C_FAINT,
                  mix * (u->bt_on ? 0.92 : 0.8),
                  TOGGLE_X - 12.0, 44.0, ALIGN_RIGHT, 1.25);

    paint_toggle(cr, u, k);
    (void)on;
}

/* ------------------------------------------------------------------ */
/*  Hero card                                                          */
/* ------------------------------------------------------------------ */

static void hero_begin(cairo_t *cr, Ui *u, int on)
{
    rounded_rect(cr, CONTENT_X, HERO_Y, CONTENT_W, HERO_H, 14.0);
    cairo_pattern_t *p = cairo_pattern_create_linear(
        CONTENT_X, HERO_Y, CONTENT_X, HERO_Y + HERO_H);
    cairo_pattern_add_color_stop_rgba(p, 0.0, 0.075, 0.080, 0.088, 0.95);
    cairo_pattern_add_color_stop_rgba(p, 0.52, 0.045, 0.048, 0.053, 0.96);
    cairo_pattern_add_color_stop_rgba(p, 1.0, 0.026, 0.028, 0.031, 0.96);
    cairo_set_source(cr, p);
    cairo_fill(cr);
    cairo_pattern_destroy(p);

    cairo_save(cr);
    rounded_rect(cr, CONTENT_X, HERO_Y, CONTENT_W, HERO_H, 14.0);
    cairo_clip(cr);

    double icx = CONTENT_X + 74.0;
    double icy = HERO_Y + 78.0;
    soft_glow(cr, icx, icy, 132.0, C_ACCENT, on ? 0.105 : 0.025);
    if (on && !u->ambient_skip) {
        for (int i = 0; i < 2; i++) {
            double ph = fmod(u->deco_t * 0.30 + i * 0.5, 1.0);
            ring(cr, icx, icy, 48.0 + ph * 24.0, 1.1,
                 C_ACCENT, 0.085 * (1.0 - ph));
        }
    }
}

static void hero_end(cairo_t *cr, int on)
{
    cairo_restore(cr);
    rounded_rect(cr, CONTENT_X + 0.5, HERO_Y + 0.5,
                 CONTENT_W - 1.0, HERO_H - 1.0, 13.5);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.62);
    cairo_stroke(cr);
    if (on) {
        rounded_rect(cr, CONTENT_X + 1.5, HERO_Y + 1.5,
                     CONTENT_W - 3.0, HERO_H - 3.0, 13.0);
        cairo_set_line_width(cr, 1.0);
        rgba(cr, C_ACCENT, 0.075);
        cairo_stroke(cr);
    }
}

static void hero_icon_plate(cairo_t *cr, Ui *u, int on, int is_wifi)
{
    /* The base cache normally omits the plate because the ambient overlay
     * repaints it.  With a modal open that overlay is suppressed, so keep
     * the plate in the base — where the modal is painted over it. */
    if (u->ambient_skip && !u->connect_open && !u->pair_open)
        return;

    double x = CONTENT_X + 28.0;
    double y = HERO_Y + 32.0;
    double w = 92.0;
    double h = 92.0;
    double cx = x + w / 2.0;
    double cy = y + h / 2.0;

    rounded_rect(cr, x, y, w, h, 24.0);
    cairo_pattern_t *p = cairo_pattern_create_linear(x, y, x, y + h);
    cairo_pattern_add_color_stop_rgba(p, 0.0, 0.075, 0.080, 0.088, 0.94);
    cairo_pattern_add_color_stop_rgba(p, 1.0, 0.022, 0.024, 0.027, 0.98);
    cairo_set_source(cr, p);
    cairo_fill(cr);
    cairo_pattern_destroy(p);

    rounded_rect(cr, x, y, w, h, 24.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.62);
    cairo_stroke(cr);
    if (on) {
        rounded_rect(cr, x + 1.0, y + 1.0, w - 2.0, h - 2.0, 23.0);
        rgba(cr, C_ACCENT, 0.18);
        cairo_stroke(cr);
    }

    /* Keep the hero glyph itself still; the rings behind the plate carry
     * the ambient motion. */
    if (is_wifi)
        wifi_glyph(cr, cx, cy - 3.0, 100.0, C_ACCENT,
                   on ? 0.96 : 0.30, u->deco_t, 0);
    else
        bt_glyph(cr, cx, cy, 55.0, C_ACCENT,
                 on ? 0.96 : 0.30, u->deco_t, 0);

    if (on)
        dot(cr, x + w - 13.0, y + h - 13.0, 2.4, C_GREEN, 0.85);
}

static void hero_stat(cairo_t *cr, double x, const char *label,
                      const char *value, double alpha, int underline)
{
    text_draw(cr, label, 7.2, 600, C_FAINT, alpha * 0.86,
              x, HERO_Y + 106.0, ALIGN_LEFT, 1.2);
    text_draw(cr, value, 10.4, 600, C_FG, alpha * 0.92,
              x, HERO_STAT_VALUE_Y, ALIGN_LEFT, 0.1);
    if (underline) {
        double w = text_width(cr, value, 10.4, 600, 0.1);
        line(cr, x, HERO_STAT_VALUE_Y + 14.0, x + w,
             HERO_STAT_VALUE_Y + 14.0, 1.0, C_ACCENT, 0.78);
    }
}

static void hero_separator(cairo_t *cr, double x)
{
    line(cr, x, HERO_Y + 108.0, x, HERO_Y + 142.0,
         1.0, C_BORDER, 0.30);
}

static void paint_hero_wifi(cairo_t *cr, Ui *u)
{
    int on = u->wifi_on;
    double a = on ? 1.0 : 0.42;
    double tx = HERO_STAT_X;

    hero_begin(cr, u, on);
    hero_icon_plate(cr, u, on, 1);

    dot(cr, tx + 3.0, HERO_Y + 29.0, 3.0,
        (on && u->wifi_connected) ? C_GREEN : C_FAINT,
        (on && u->wifi_connected) ? 0.9 : 0.55);
    text_draw(cr, !on ? "RADIO OFF" :
              (u->wifi_connected ? "CONNECTED" : "NOT CONNECTED"),
              8.5, 600,
              !on ? C_FAINT : (u->wifi_connected ? C_GREEN : C_DIM),
              a * 0.95, tx + 14.0, HERO_Y + 22.0, ALIGN_LEFT, 1.45);

    const char *title = !on ? "Wi-Fi is off" :
                        (u->wifi_connected ? u->ssid : "Not connected");
    text_draw(cr, title, 23.5, 700, C_FG, on ? 0.97 : 0.40,
              tx, HERO_Y + 38.0, ALIGN_LEFT, 0.0);

    char sub[192];
    if (!on)
        snprintf(sub, sizeof sub, "Enable the radio to scan for networks.");
    else if (u->wifi_connected)
        snprintf(sub, sizeof sub, "%s · NetworkManager",
                 u->security[0] ? u->security : "Wireless network");
    else
        snprintf(sub, sizeof sub, "No active connection");
    text_draw(cr, sub, 9.2, 400, C_DIM, a * 0.80,
              tx, HERO_Y + 76.0, ALIGN_LEFT, 0.15);

    char sig[32];
    snprintf(sig, sizeof sig, "%d%%", u->signal);
    hero_stat(cr, tx, "IP ADDRESS",
              (on && u->wifi_connected && u->ip[0]) ? u->ip : "—", a, 0);
    hero_stat(cr, tx + 148.0, "SIGNAL",
              (on && u->wifi_connected) ? sig : "—", a, 0);
    hero_stat(cr, tx + 294.0, "SECURITY",
              (on && u->wifi_connected && u->security[0]) ?
              u->security : "—", a, 0);
    hero_separator(cr, tx + 132.0);
    hero_separator(cr, tx + 278.0);

    hero_end(cr, on);
}

static void paint_hero_bt(cairo_t *cr, Ui *u)
{
    int on = u->bt_on;
    int has_adapter = u->bt_adapter_id[0] != 0;
    double a = on ? 1.0 : 0.42;
    double tx = HERO_STAT_X;

    hero_begin(cr, u, on);
    hero_icon_plate(cr, u, on, 0);

    dot(cr, tx + 3.0, HERO_Y + 29.0, 3.0,
        on ? C_GREEN : C_FAINT, on ? 0.9 : 0.55);
    text_draw(cr, !has_adapter ? "NO ADAPTER" :
              (on ? "POWERED ON" : "RADIO OFF"), 8.5, 600,
              on ? C_GREEN : C_FAINT, a * 0.95,
              tx + 14.0, HERO_Y + 22.0, ALIGN_LEFT, 1.45);

    text_draw(cr, "Bluetooth", 23.5, 700, C_FG, on ? 0.97 : 0.40,
              tx, HERO_Y + 38.0, ALIGN_LEFT, 0.0);

    char sub[192];
    if (!has_adapter)
        snprintf(sub, sizeof sub, "No Bluetooth adapter detected.");
    else if (!on)
        snprintf(sub, sizeof sub, "Enable the radio to manage devices.");
    else if (u->bt_name[0])
        snprintf(sub, sizeof sub, "%s · adapter %s",
                 u->bt_name, u->bt_adapter_id);
    else
        snprintf(sub, sizeof sub, "BlueZ · adapter %s", u->bt_adapter_id);
    text_draw(cr, sub, 9.2, 400, C_DIM, a * 0.80,
              tx, HERO_Y + 76.0, ALIGN_LEFT, 0.15);

    char paired[32];
    snprintf(paired, sizeof paired, "%d %s", u->bt_paired_total,
             u->bt_paired_total == 1 ? "device" : "devices");
    const char *discoverable = !on ? "—" :
                               (u->bt_discoverable ? "Yes" : "No");
    const char *adapter_value = has_adapter ? u->bt_adapter_id : "None";
    int adapter_hot = u->hover_bt_adapter || u->bt_picker_open;
    hero_stat(cr, tx, "ADAPTER", adapter_value, a, adapter_hot);
    hero_stat(cr, tx + 148.0, "PAIRED",
              on ? paired : "—", a, 0);
    hero_stat(cr, tx + 294.0, "DISCOVERABLE", discoverable, a,
              u->hover_bt_discoverable);
    hero_separator(cr, tx + 132.0);
    hero_separator(cr, tx + 278.0);

    hero_end(cr, on);
}

/* ------------------------------------------------------------------ */
/*  Lists                                                              */
/* ------------------------------------------------------------------ */

static void section_action_ambient(cairo_t *cr, Ui *u, int action_kind)
{
    double bw = action_kind == 0 ? 78.0 : 92.0;
    double bx = LIST_RIGHT - bw;
    double by = SECTION_Y - 6.0;
    int hover = action_kind == 0 ? u->hover_scan : u->hover_pair;
    int enabled = action_kind == 0 ? u->wifi_on : u->bt_on;
    unsigned ic = enabled ? (hover ? C_ACCENT_HI : C_ACCENT) : C_FAINT;
    double ia = enabled ? (hover ? 1.0 : 0.82) : 0.35;

    if (action_kind == 0) {
        double ix = bx + 18.0;
        double iy = by + 14.0;
        radar_icon(cr, ix, iy, 6.2, ic, ia);

        /* Keep the spinner up for the whole scan, with a minimum visible
         * window so a fast scan doesn't reduce it to a single flash. */
        if (enabled && (u->wifi_scanning ||
                        u->t < u->wifi_scan_anim_until)) {
            radar_sweep(cr, ix, iy, 6.2, ia, u->t);
            double a = fmod(u->t * 2.2, 2.0 * PI);
            cairo_set_line_width(cr, 1.4);
            cairo_new_path(cr);
            cairo_arc(cr, ix, iy, 8.5, a, a + PI * 1.25);
            rgba(cr, C_ACCENT, 0.9);
            cairo_stroke(cr);
        }
    }
}

static void section_header(cairo_t *cr, Ui *u, const char *label,
                           const char *action, int action_kind)
{
    text_draw(cr, label, 8.9, 600, C_FAINT, 0.95,
              CONTENT_X, SECTION_Y, ALIGN_LEFT, 1.65);

    double bw = action_kind == 0 ? 78.0 : 92.0;
    double bx = LIST_RIGHT - bw;
    double by = SECTION_Y - 6.0;
    int hover = action_kind == 0 ? u->hover_scan : u->hover_pair;
    int enabled = action_kind == 0 ? u->wifi_on : u->bt_on;

    rounded_rect(cr, bx, by, bw, 28.0, 8.0);
    rgba(cr, hover && enabled ? C_CARD_HI : C_CARD, 0.90);
    cairo_fill_preserve(cr);
    rounded_rect(cr, bx, by, bw, 28.0, 8.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, hover && enabled ? C_ACCENT : C_BORDER,
         hover && enabled ? 0.34 : 0.45);
    cairo_stroke(cr);

    unsigned ic = enabled ? (hover ? C_ACCENT_HI : C_ACCENT) : C_FAINT;
    double ia = enabled ? (hover ? 1.0 : 0.82) : 0.35;
    if (action_kind == 0) {
        text_draw(cr, action, 8.0, 600, ic, ia,
                  bx + 33.0, by + 8.0, ALIGN_LEFT, 1.1);
    } else if (u->bt_discovering) {
        /* Scanning is spelled out by the label, so drop the plus icon and
         * center the word in the button. */
        text_draw(cr, action, 8.0, 600, ic, ia,
                  bx + bw / 2.0, by + 8.0, ALIGN_CENTER, 1.1);
    } else {
        plus_icon(cr, bx + 17.0, by + 14.0, 8.0, ic, ia);
        text_draw(cr, action, 8.0, 600, ic, ia,
                  bx + 29.0, by + 8.0, ALIGN_LEFT, 1.1);
    }

    if (!u->ambient_skip)
        section_action_ambient(cr, u, action_kind);
}

static void row_shell(cairo_t *cr, Ui *u, double y, int connected,
                      int hover)
{
    rounded_rect(cr, CONTENT_X, y, LIST_W, ROW_H, 10.0);
    if (connected) {
        rgba(cr, C_ACCENT, 0.045 + (hover ? 0.018 : 0.0));
        cairo_fill_preserve(cr);
        rounded_rect(cr, CONTENT_X, y, LIST_W, ROW_H, 10.0);
        cairo_set_line_width(cr, 1.0);
        rgba(cr, C_ACCENT, hover ? 0.38 : 0.26);
        cairo_stroke(cr);
    } else {
        rgba(cr, hover ? C_CARD_HI : C_CARD, hover ? 0.96 : 0.72);
        cairo_fill_preserve(cr);
        rounded_rect(cr, CONTENT_X, y, LIST_W, ROW_H, 10.0);
        cairo_set_line_width(cr, 1.0);
        rgba(cr, C_BORDER, hover ? 0.62 : 0.34);
        cairo_stroke(cr);
    }

    if (connected) {
        rounded_rect(cr, CONTENT_X + 0.5, y + 12.0, 2.5, 30.0, 1.2);
        rgba(cr, C_ACCENT, 0.85);
        cairo_fill(cr);
    }
}

static int action_is_forget(int kind)
{
    return kind == WIFI_ACTION_FORGET || kind == BT_ACTION_FORGET;
}

static int action_is_connect(int kind)
{
    return kind == BT_ACTION_CONNECT || kind == BT_ACTION_PAIR;
}

static void row_action_rect(int kind, double right, double y,
                            double *x, double *w)
{
    if (action_is_forget(kind)) {
        *w = ROW_ACTION_FORGET_W;
        *x = right - ROW_ACTION_FORGET_W;
    } else if (kind == BT_ACTION_PAIR) {
        /* Wi-Fi and the generic two-button layout keep the narrow slot at
         * the right edge. Bluetooth rows use bt_row_action_rect(). */
        *w = ROW_ACTION_FORGET_W;
        *x = right - *w;
    } else {
        *w = ROW_ACTION_DISCONNECT_W;
        *x = right - ROW_ACTION_FORGET_W - ROW_ACTION_GAP -
             ROW_ACTION_DISCONNECT_W;
    }
    (void)y;
}

/* Connected rows get an extra TRUST slot. It is deliberately limited to
 * connected devices: PAIR on a Nearby row already trusts and connects in one
 * action, so unconnected rows keep their compact two-button layout. */
static int bt_row_trust_visible(const Ui *u, int row)
{
    return u->tab == TAB_BLUETOOTH && row >= 0 && row < u->bt_count &&
           u->bt[row].connected;
}

/* Bluetooth rows share one geometry helper so painting and hit-testing cannot
 * drift: main connect/disconnect on the left, TRUST (connected only), then
 * PAIR/FORGET at the right edge. */
static void bt_row_action_rect(const Ui *u, int row, int kind, double right,
                               double y, double *x, double *w)
{
    (void)y;
    if (kind == BT_ACTION_FORGET) {
        *w = ROW_ACTION_FORGET_W;
        *x = right - *w;
    } else if (kind == BT_ACTION_TRUST) {
        *w = ROW_ACTION_TRUST_W;
        *x = right - ROW_ACTION_FORGET_W - ROW_ACTION_GAP - *w;
    } else if (kind == BT_ACTION_PAIR) {
        *w = ROW_ACTION_FORGET_W;
        *x = right - *w;
    } else {
        *w = ROW_ACTION_DISCONNECT_W;
        double used = ROW_ACTION_FORGET_W + ROW_ACTION_GAP;
        if (bt_row_trust_visible(u, row))
            used += ROW_ACTION_TRUST_W + ROW_ACTION_GAP;
        *x = right - used - *w;
    }
}

static void paint_row_action(cairo_t *cr, Ui *u, int row, int kind,
                             double x, double y, double w)
{
    int hovered = (u->hover_row_action_idx == row &&
                   u->hover_row_action == kind);
    int forget = action_is_forget(kind);
    int connect = action_is_connect(kind);
    unsigned fg = forget ? C_DIM : C_ACCENT;
    unsigned border = forget ? C_RED : C_ACCENT;
    if (hovered)
        fg = forget ? C_RED : C_ACCENT_HI;

    rounded_rect(cr, x, y, w, ROW_ACTION_H, 5.0);
    rgba(cr, hovered ? C_CARD_HI : C_TRACK, hovered ? 0.96 : 0.82);
    cairo_fill_preserve(cr);
    rounded_rect(cr, x, y, w, ROW_ACTION_H, 5.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, border, hovered ? 0.54 : (forget ? 0.22 : 0.32));
    cairo_stroke(cr);

    const char *label = "DISCONNECT";
    if (forget)
        label = "FORGET";
    else if (kind == BT_ACTION_PAIR)
        label = "PAIR";
    else if (kind == BT_ACTION_TRUST)
        label = "TRUST";
    else if (connect)
        label = "CONNECT";
    text_draw(cr, label, 7.2, 600, fg,
              hovered ? 0.95 : (forget ? 0.66 : 0.82),
              x + w / 2.0, y + 5.5, ALIGN_CENTER, 0.8);
}

static int list_item_count(const Ui *u)
{
    if (u->tab == TAB_WIFI)
        return u->net_count;
    return u->bt_count + u->bt_found_count;
}

static double list_max_scroll(const Ui *u)
{
    double content = list_item_count(u) * ROW_STRIDE - ROW_GAP;
    double max = content - LIST_VIEW_H;
    return max > 0.0 ? max : 0.0;
}

static void list_scroll_by(Ui *u, double rows)
{
    u->list_scroll_target = clampd(u->list_scroll_target + rows * ROW_STRIDE,
                                   0.0, list_max_scroll(u));
}

/* Thin scrollbar on the right edge of the list viewport. */
/* Sub-pixel snap for scroll offsets. Rows are drawn on a 1/4 px grid: small
 * enough that the motion reads as continuous, large enough that text origins
 * stay on a stable grid instead of landing on arbitrary fractions. */
#define SCROLL_SNAP_PX 0.25
static double scroll_snap_val(double v)
{
    return floor(v / SCROLL_SNAP_PX + 0.5) * SCROLL_SNAP_PX;
}

static void paint_list_scrollbar(cairo_t *cr, Ui *u)
{
    if (u->base_skip_list) return;
    double content = list_item_count(u) * ROW_STRIDE - ROW_GAP;
    if (content <= LIST_VIEW_H)
        return;

    double x = LIST_RIGHT + 6.0;
    rounded_rect(cr, x, LIST_Y, 3.0, LIST_VIEW_H, 1.5);
    rgba(cr, C_TRACK, 0.30);
    cairo_fill(cr);

    double thumb_h = LIST_VIEW_H * (LIST_VIEW_H / content);
    if (thumb_h < 20.0)
        thumb_h = 20.0;
    double max = content - LIST_VIEW_H;
    double frac = max > 0.0
        ? clampd(scroll_snap_val(u->list_scroll) / max, 0.0, 1.0) : 0.0;
    double y = LIST_Y + frac * (LIST_VIEW_H - thumb_h);
    rounded_rect(cr, x, y, 3.0, thumb_h, 1.5);
    rgba(cr, C_ACCENT, 0.48);
    cairo_fill(cr);
}

static void paint_wifi_list(cairo_t *cr, Ui *u)
{
    if (u->base_skip_list) return;
    int count = u->net_count;
    /* Sub-pixel snapped offset: the ease state stays fractional, rows are
     * drawn on a quarter-pixel grid, the same rule as the other JT clients. */
    double scroll = scroll_snap_val(u->list_scroll);
    int first = (int)(scroll / ROW_STRIDE);
    if (first < 0)
        first = 0;
    double shift = scroll - first * ROW_STRIDE;
    for (int i = first; i < count && i < first + LIST_VISIBLE_ROWS;
         i++) {
        WifiNet *n = &u->nets[i];
        double y = LIST_Y - shift + (i - first) * ROW_STRIDE;
        int hover = (u->hover_row == i);
        row_shell(cr, u, y, n->connected, hover);

        unsigned bar_col = n->connected ? C_ACCENT : C_DIM;
        signal_bars(cr, CONTENT_X + 22.0, y + 35.0,
                    signal_level(n->signal), bar_col,
                    n->connected ? 0.95 : 0.58);

        text_draw(cr, n->ssid, 11.8, n->connected ? 600 : 500,
                  C_FG, n->connected ? 0.96 :
                  (n->saved && n->signal < 0 ? 0.68 : 0.78),
                  CONTENT_X + 52.0, y + 11.0, ALIGN_LEFT, 0.0);

        const char *sec;
        if (n->security[0]) {
            sec = n->security;
        } else if (n->saved) {
            sec = n->signal < 0 ? "Not in range" : "Saved network";
        } else {
            sec = "Open network";
        }
        text_draw(cr, sec, 8.4, 400, C_DIM, 0.62,
                  CONTENT_X + 52.0, y + 29.0, ALIGN_LEFT, 0.15);
        if (n->saved && !n->connected) {
            double sw = text_width(cr, sec, 8.4, 400, 0.15);
            text_draw(cr, "·  CONNECTED BEFORE", 7.2, 600, C_ACCENT, 0.80,
                      CONTENT_X + 52.0 + sw + 5.0, y + 29.0,
                      ALIGN_LEFT, 0.7);
        }

        int locked = n->security[0] && strstr(n->security, "WPA");
        if (!locked && n->security[0] && strstr(n->security, "WEP"))
            locked = 1;
        if (locked && !n->connected && !n->saved)
            lock_glyph(cr, LIST_RIGHT - 80.0, y + 27.0,
                       12.0, C_FAINT, 0.62);

        char pct[16];
        if (n->signal >= 0) {
            snprintf(pct, sizeof pct, "%d%%", n->signal);
            text_draw(cr, pct, 10.0, 600,
                      n->connected ? C_ACCENT : C_DIM,
                      n->connected ? 0.9 : 0.62,
                      LIST_RIGHT - 20.0, y + 10.0,
                      ALIGN_RIGHT, 0.0);
        } else {
            text_draw(cr, "SAVED", 7.4, 600, C_FAINT, 0.62,
                      LIST_RIGHT - 20.0, y + 10.0,
                      ALIGN_RIGHT, 0.9);
        }

        int busy = (u->wifi_action_kind != WIFI_ACTION_NONE &&
                    u->wifi_action_row == i);
        if (busy) {
            const char *label = u->wifi_action_kind == WIFI_ACTION_DISCONNECT ?
                                "DISCONNECTING…" :
                                (u->wifi_action_kind == WIFI_ACTION_FORGET ?
                                 "FORGETTING…" : "CONNECTING…");
            text_draw(cr, label, 7.4, 600, C_ACCENT, 0.86,
                      LIST_RIGHT - 20.0, y + 29.0,
                      ALIGN_RIGHT, 0.8);
        } else if (n->connected || n->saved) {
            double right = LIST_RIGHT - ROW_ACTION_RIGHT_PAD;
            double ay = y + ROW_ACTION_Y_OFF;
            if (n->connected) {
                double ax, aw;
                row_action_rect(WIFI_ACTION_DISCONNECT, right, ay,
                                &ax, &aw);
                paint_row_action(cr, u, i, WIFI_ACTION_DISCONNECT,
                                 ax, ay, aw);
            }
            if (n->saved || n->connected) {
                double ax, aw;
                row_action_rect(WIFI_ACTION_FORGET, right, ay, &ax, &aw);
                paint_row_action(cr, u, i, WIFI_ACTION_FORGET, ax, ay, aw);
            }
        } else {
            text_draw(cr, hover ? "CONNECT" : "Available",
                      8.2, 500,
                      hover ? C_ACCENT : C_FAINT,
                      hover ? 0.90 : 0.62,
                      LIST_RIGHT - 20.0, y + 29.0,
                      ALIGN_RIGHT, 0.1);
        }
    }
}

static const char *dev_kind_name(DevKind k)
{
    switch (k) {
    case DEV_HEADPHONES: return "Headphones";
    case DEV_EARBUDS:    return "Earbuds";
    case DEV_MOUSE:      return "Mouse";
    case DEV_KEYBOARD:   return "Keyboard";
    case DEV_GAMEPAD:    return "Game controller";
    default:             return "Bluetooth device";
    }
}

static void paint_bt_list(cairo_t *cr, Ui *u)
{
    if (u->base_skip_list) return;
    int total = u->bt_count + u->bt_found_count;
    /* Sub-pixel snapped offset, same rule as the Wi-Fi list above. */
    double scroll = scroll_snap_val(u->list_scroll);
    int first = (int)(scroll / ROW_STRIDE);
    if (first < 0)
        first = 0;
    double shift = scroll - first * ROW_STRIDE;
    for (int i = first;
         i < total && i < first + LIST_VISIBLE_ROWS; i++) {
        int found = i >= u->bt_count;
        BtDev *d = found ? &u->bt_found[i - u->bt_count] : &u->bt[i];
        double y = LIST_Y - shift + (i - first) * ROW_STRIDE;
        int hover = (u->hover_row == i);
        row_shell(cr, u, y, d->connected, hover);

        rounded_rect(cr, CONTENT_X + 22.0, y + 12.0, 30.0, 30.0, 8.0);
        rgba(cr, C_TRACK, 0.92);
        cairo_fill_preserve(cr);
        rounded_rect(cr, CONTENT_X + 22.0, y + 12.0, 30.0, 30.0, 8.0);
        cairo_set_line_width(cr, 1.0);
        rgba(cr, C_BORDER, 0.38);
        cairo_stroke(cr);
        device_glyph(cr, d->kind, CONTENT_X + 37.0, y + 27.0,
                     17.0, d->connected ? C_ACCENT : (found ? C_ACCENT : C_DIM),
                     d->connected ? 0.95 : 0.75);

        text_draw(cr, d->name, 11.8, d->connected ? 600 : 500,
                  C_FG, d->connected ? 0.96 : 0.80,
                  CONTENT_X + 62.0, y + 11.0, ALIGN_LEFT, 0.0);
        char sub[128];
        if (found)
            snprintf(sub, sizeof sub, "%s", d->mac);
        else
            snprintf(sub, sizeof sub, "%s%s", dev_kind_name(d->kind),
                     d->trusted ? "  ( trusted )" : "");
        text_draw(cr, sub, 8.4, 400, C_DIM, 0.62,
                  CONTENT_X + 62.0, y + 29.0, ALIGN_LEFT, 0.15);

        const char *status = found ? "Nearby" :
                             (d->connected ? "Connected" : "Paired");
        unsigned sc = found ? C_ACCENT : (d->connected ? C_GREEN : C_FAINT);
        double sa = found ? 0.80 : (d->connected ? 0.88 : 0.62);
        text_draw(cr, status, 8.8, 500, sc, sa,
                  LIST_RIGHT - 20.0, y + 10.0,
                  ALIGN_RIGHT, 0.1);

        int busy = (u->bt_action_kind != BT_ACTION_NONE &&
                    u->bt_action_row == i);
        if (busy) {
            const char *label = "CONNECTING…";
            if (u->bt_action_kind == BT_ACTION_PAIR)
                label = "PAIRING…";
            else if (u->bt_action_kind == BT_ACTION_DISCONNECT)
                label = "DISCONNECTING…";
            else if (u->bt_action_kind == BT_ACTION_FORGET)
                label = "FORGETTING…";
            else if (u->bt_action_kind == BT_ACTION_TRUST)
                label = "TRUSTING…";
            text_draw(cr, label, 7.4, 600, C_ACCENT, 0.86,
                      LIST_RIGHT - 20.0, y + 29.0,
                      ALIGN_RIGHT, 0.8);
        } else {
            double right = LIST_RIGHT - ROW_ACTION_RIGHT_PAD;
            double ay = y + ROW_ACTION_Y_OFF;
            double ax, aw;
            if (found) {
                bt_row_action_rect(u, i, BT_ACTION_CONNECT, right, ay,
                                   &ax, &aw);
                paint_row_action(cr, u, i, BT_ACTION_CONNECT, ax, ay, aw);
                bt_row_action_rect(u, i, BT_ACTION_PAIR, right, ay,
                                   &ax, &aw);
                paint_row_action(cr, u, i, BT_ACTION_PAIR, ax, ay, aw);
            } else {
                int main_kind = d->connected ? BT_ACTION_DISCONNECT :
                                              BT_ACTION_CONNECT;
                bt_row_action_rect(u, i, main_kind, right, ay, &ax, &aw);
                paint_row_action(cr, u, i, main_kind, ax, ay, aw);
                if (bt_row_trust_visible(u, i)) {
                    bt_row_action_rect(u, i, BT_ACTION_TRUST, right, ay,
                                       &ax, &aw);
                    paint_row_action(cr, u, i, BT_ACTION_TRUST, ax, ay, aw);
                }
                bt_row_action_rect(u, i, BT_ACTION_FORGET, right, ay,
                                   &ax, &aw);
                paint_row_action(cr, u, i, BT_ACTION_FORGET, ax, ay, aw);
            }
        }
    }
}

static int bt_adapter_card_visible(const Ui *u)
{
    if (!u->bt_on || u->bt_discovering || u->bt_count == 0 ||
        u->bt_count >= MAX_BT)
        return 0;
    /* Same bottom pinning rule as the painter; the card must not cover rows. */
    if (LIST_Y + u->bt_count * ROW_STRIDE > BT_ADAPTER_CARD_Y - 8.0)
        return 0;
    return 1;
}

static void paint_bt_adapter_card(cairo_t *cr, Ui *u)
{
    if (!bt_adapter_card_visible(u))
        return;

    double y = BT_ADAPTER_CARD_Y;
    int hot = u->hover_bt_adapter_card || u->bt_picker_from_card;

    rounded_rect(cr, CONTENT_X, y, LIST_W, BT_ADAPTER_CARD_H, 10.0);
    rgba(cr, hot ? C_CARD_HI : C_CARD, hot ? 0.78 : 0.48);
    cairo_fill_preserve(cr);
    rounded_rect(cr, CONTENT_X, y, LIST_W, BT_ADAPTER_CARD_H, 10.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, hot ? C_ACCENT : C_BORDER, hot ? 0.65 : 0.30);
    cairo_stroke(cr);

    double tx = CONTENT_X + 18.0;
    text_draw(cr, "ADAPTER", 7.0, 600, C_FAINT, 0.8,
              tx, y + 10.0, ALIGN_LEFT, 1.2);
    const char *adapter = u->bt_adapter_id[0] ? u->bt_adapter_id : "None";
    text_draw(cr, adapter, 9.5, 600,
              hot ? C_ACCENT_HI : C_DIM, 0.85,
              tx, y + 24.0, ALIGN_LEFT, 0.1);

    tx = CONTENT_X + 170.0;
    text_draw(cr, "CONTROLLER", 7.0, 600, C_FAINT, 0.8,
              tx, y + 10.0, ALIGN_LEFT, 1.2);
    text_draw(cr, u->bt_name[0] ? u->bt_name : "BlueZ",
              9.5, 500, C_DIM, 0.85, tx, y + 24.0, ALIGN_LEFT, 0.1);

    tx = LIST_RIGHT - 18.0;
    text_draw(cr, "DISCOVERABLE", 7.0, 600, C_FAINT, 0.8,
              tx, y + 10.0, ALIGN_RIGHT, 1.2);
    text_draw(cr, u->bt_discoverable ? "Yes" : "No", 9.5, 600,
              u->bt_discoverable ? C_GREEN : C_DIM,
              u->bt_discoverable ? 0.88 : 0.75,
              tx, y + 24.0, ALIGN_RIGHT, 0.1);
}

static void bt_picker_rect(const Ui *u, double *ox, double *oy,
                           double *ow, double *oh)
{
    double h = BT_PICKER_HEADER_H +
               u->adapter_count * BT_PICKER_ITEM_H + 8.0;
    /* Hang the menu from the hero card's bottom-left corner. The left edges
     * line up exactly; the 5px pad is only the vertical gap below the card. */
    double x = CONTENT_X;
    double y = HERO_Y + HERO_H + BT_PICKER_PAD;
    if (x + BT_PICKER_W > LIST_RIGHT)
        x = LIST_RIGHT - BT_PICKER_W;
    if (x < CONTENT_X)
        x = CONTENT_X;
    if (y + h > WIN_H - 48.0)
        y = WIN_H - 48.0 - h;
    if (y < 4.0)
        y = 4.0;
    *ox = x; *oy = y; *ow = BT_PICKER_W; *oh = h;
}

static void paint_bt_picker(cairo_t *cr, Ui *u)
{
    if (!u->bt_picker_open || u->adapter_count <= 0)
        return;

    double x, y, w, h;
    bt_picker_rect(u, &x, &y, &w, &h);
    cairo_save(cr);

    rounded_rect(cr, x + 2.0, y + 3.0, w, h, 12.0);
    rgba(cr, 0x000000, 0.42);
    cairo_fill(cr);

    rounded_rect(cr, x, y, w, h, 12.0);
    rgba(cr, C_CARD, 0.98);
    cairo_fill_preserve(cr);
    rounded_rect(cr, x, y, w, h, 12.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.72);
    cairo_stroke(cr);

    text_draw(cr, "BLUETOOTH ADAPTERS", 7.2, 600, C_FAINT, 0.84,
              x + 14.0, y + 10.0, ALIGN_LEFT, 1.2);
    char count[32];
    snprintf(count, sizeof count, "%d available", u->adapter_count);
    text_draw(cr, count, 7.2, 500, C_FAINT, 0.62,
              x + w - 14.0, y + 10.0, ALIGN_RIGHT, 0.2);
    line(cr, x + 10.0, y + BT_PICKER_HEADER_H - 1.0,
         x + w - 10.0, y + BT_PICKER_HEADER_H - 1.0,
         1.0, C_BORDER, 0.30);

    for (int i = 0; i < u->adapter_count; i++) {
        BtAdapter *ad = &u->adapters[i];
        double iy = y + BT_PICKER_HEADER_H + i * BT_PICKER_ITEM_H;
        int hot = u->bt_picker_item == i;
        int selected = i == u->adapter_sel;

        if (hot) {
            rounded_rect(cr, x + 6.0, iy + 2.0, w - 12.0,
                         BT_PICKER_ITEM_H - 4.0, 7.0);
            rgba(cr, C_CARD_HI, 0.92);
            cairo_fill(cr);
        }
        if (selected) {
            rounded_rect(cr, x + 6.0, iy + 2.0, w - 12.0,
                         BT_PICKER_ITEM_H - 4.0, 7.0);
            rgba(cr, C_ACCENT, 0.14);
            cairo_fill(cr);
        }

        dot(cr, x + 17.0, iy + BT_PICKER_ITEM_H / 2.0, 3.0,
            ad->powered ? C_GREEN : C_FAINT,
            ad->powered ? 0.88 : 0.45);
        text_draw(cr, ad->id, 10.2, 600,
                  selected ? C_ACCENT_HI : C_FG, selected ? 0.96 : 0.82,
                  x + 28.0, iy + 6.0, ALIGN_LEFT, 0.1);
        text_draw(cr, ad->name[0] ? ad->name : "BlueZ", 8.2, 400,
                  C_DIM, 0.64, x + 28.0, iy + 20.0, ALIGN_LEFT, 0.15);

        const char *state = selected ? "ACTIVE" :
                            (ad->discovering ? "SCANNING" :
                             (ad->powered ? "ON" : "OFF"));
        text_draw(cr, state, 7.4, 600,
                  selected ? C_ACCENT : (ad->powered ? C_GREEN : C_FAINT),
                  selected ? 0.82 : 0.55,
                  x + w - 14.0, iy + 13.0, ALIGN_RIGHT, 0.6);
    }
    cairo_restore(cr);
}

/* ------------------------------------------------------------------ */
/*  Empty states and tab bodies                                        */
/* ------------------------------------------------------------------ */

static void paint_empty_state(cairo_t *cr, Ui *u, int is_wifi, int radio_off,
                              int searching)
{
    double cx = CONTENT_X + CONTENT_W / 2.0;
    double card_y = LIST_Y;
    double card_h = 240.0;

    rounded_rect(cr, CONTENT_X, card_y, CONTENT_W, card_h, 12.0);
    rgba(cr, C_CARD, 0.38);
    cairo_fill_preserve(cr);
    rounded_rect(cr, CONTENT_X, card_y, CONTENT_W, card_h, 12.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.28);
    cairo_stroke(cr);

    double icon_y = card_y + 54.0;
    if (is_wifi)
        wifi_glyph(cr, cx, icon_y - 6.0, 72.0, C_ACCENT,
                   radio_off ? 0.20 : 0.16, u->deco_t, 0);
    else
        bt_glyph(cr, cx, icon_y, 44.0, C_ACCENT,
                 radio_off ? 0.20 : 0.16, u->deco_t, 0);

    if (radio_off) {
        line(cr, cx - 24.0, icon_y - 20.0,
             cx + 24.0, icon_y + 24.0, 2.2, C_FAINT, 0.52);
    }

    const char *title;
    const char *sub;
    if (radio_off) {
        title = is_wifi ? "Wireless radio is off" : "Bluetooth is off";
        sub = is_wifi ? "Turn the radio on to see nearby networks."
                      : "Turn the radio on to manage devices.";
    } else if (searching) {
        title = "Searching for devices…";
        sub = "Nearby Bluetooth devices will appear here.";
    } else {
        title = is_wifi ? "No networks found" : "No paired devices";
        sub = is_wifi ? "Use SCAN to look again."
                      : "Use PAIR NEW to add a device.";
    }

    text_draw(cr, title, 17.0, 600, C_FG, 0.82,
              cx, card_y + 102.0, ALIGN_CENTER, 0.0);
    text_draw(cr, sub, 9.2, 400, C_DIM, 0.68,
              cx, card_y + 130.0, ALIGN_CENTER, 0.15);

    if (radio_off) {
        double bw = is_wifi ? 158.0 : 190.0;
        double bh = 38.0;
        double bx = cx - bw / 2.0;
        double by = card_y + 162.0;
        int hov = u->hover_enable;
        rounded_rect(cr, bx, by, bw, bh, bh / 2.0);
        rgba(cr, C_ACCENT, hov ? 0.17 : 0.10);
        cairo_fill_preserve(cr);
        rounded_rect(cr, bx, by, bw, bh, bh / 2.0);
        cairo_set_line_width(cr, 1.0);
        rgba(cr, C_ACCENT, hov ? 0.62 : 0.40);
        cairo_stroke(cr);
        text_draw(cr, is_wifi ? "ENABLE WI-FI" : "ENABLE BLUETOOTH",
                  8.8, 600, C_ACCENT, hov ? 1.0 : 0.88,
                  cx, by + 13.0, ALIGN_CENTER, 1.45);
    }
}

static void paint_footer(cairo_t *cr, Ui *u)
{
    double fy = WIN_H - 42.0;
    line(cr, CONTENT_X, fy, WIN_W - 24.0, fy,
         1.0, C_BORDER, 0.22);

    double mix = u->tab_mix;
    if (mix < 0.999) {
        if (u->wifi_msg[0]) {
            unsigned mc = u->wifi_msg_ok ? C_GREEN : C_RED;
            dot(cr, CONTENT_X + 3.0, WIN_H - 29.0, 2.5, mc,
                (1.0 - mix) * 0.85);
            text_draw(cr, u->wifi_msg, 8.2, 500, mc,
                      (1.0 - mix) * 0.82, CONTENT_X + 12.0, WIN_H - 35.0,
                      ALIGN_LEFT, 0.2);
        } else {
            dot(cr, CONTENT_X + 3.0, WIN_H - 29.0, 2.5,
                u->wifi_on ? C_GREEN : C_FAINT,
                (1.0 - mix) * (u->wifi_on ? 0.85 : 0.50));
            text_draw(cr, u->wifi_on ? "Wi-Fi radio enabled" :
                      "Wi-Fi radio off",
                      8.2, 500, u->wifi_on ? C_DIM : C_FAINT,
                      (1.0 - mix) * 0.72, CONTENT_X + 12.0, WIN_H - 35.0,
                      ALIGN_LEFT, 0.35);
        }
    }
    if (mix > 0.001) {
        if (u->bt_msg[0]) {
            unsigned mc = u->bt_msg_ok ? C_GREEN : C_RED;
            dot(cr, CONTENT_X + 3.0, WIN_H - 29.0, 2.5, mc, mix * 0.85);
            text_draw(cr, u->bt_msg, 8.2, 500, mc,
                      mix * 0.82, CONTENT_X + 12.0, WIN_H - 35.0,
                      ALIGN_LEFT, 0.2);
        } else {
            dot(cr, CONTENT_X + 3.0, WIN_H - 29.0, 2.5,
                u->bt_on ? C_GREEN : C_FAINT,
                mix * (u->bt_on ? 0.85 : 0.50));
            text_draw(cr, u->bt_on ? "Bluetooth powered on" :
                      "Bluetooth powered off",
                      8.2, 500, u->bt_on ? C_DIM : C_FAINT,
                      mix * 0.72, CONTENT_X + 12.0, WIN_H - 35.0,
                      ALIGN_LEFT, 0.35);
        }
    }

    text_draw(cr, "WAYLAND · CAIRO + PANGO", 7.6, 500,
              C_FAINT, 0.55, WIN_W - 24.0, WIN_H - 34.0,
              ALIGN_RIGHT, 1.25);
}

static void connect_password_mask(const char *pass, char *out, size_t cap)
{
    size_t m = 0;
    if (cap == 0)
        return;
    for (const char *p = pass; *p && m + 4 < cap; p++) {
        if ((*p & 0xC0) != 0x80) {
            out[m++] = (char)0xE2;
            out[m++] = (char)0x80;
            out[m++] = (char)0xA2;
        }
    }
    out[m] = 0;
}

static void paint_connect_modal(cairo_t *cr, Ui *u)
{
    if (!u->connect_open)
        return;

    /* Dim the panel so the dialog reads as a modal layer. */
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.62);
    cairo_paint(cr);

    double x = MODAL_X;
    double y = MODAL_Y;
    double w = MODAL_W;
    double h = MODAL_H;

    /* Soft drop shadow. */
    rounded_rect(cr, x + 4.0, y + 10.0, w, h, 15.0);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.55);
    cairo_fill(cr);

    rounded_rect(cr, x, y, w, h, 15.0);
    rgba(cr, C_CARD_HI, 0.99);
    cairo_fill_preserve(cr);
    rounded_rect(cr, x, y, w, h, 15.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.72);
    cairo_stroke(cr);

    /* Accent hairline along the top edge. */
    line(cr, x + 22.0, y + 0.5, x + w - 22.0, y + 0.5,
         1.2, C_ACCENT, 0.55);

    text_draw(cr, "CONNECT TO WI-FI", 7.8, 600, C_ACCENT, 0.86,
              x + MODAL_PAD, y + 20.0, ALIGN_LEFT, 1.8);

    char title[96];
    snprintf(title, sizeof title, "%s", u->connect_ssid);
    cairo_save(cr);
    cairo_rectangle(cr, x + MODAL_PAD, y + 34.0,
                    w - MODAL_PAD * 2.0, 24.0);
    cairo_clip(cr);
    text_draw(cr, title, 15.0, 600, C_FG, 0.97,
              x + MODAL_PAD, y + 37.0, ALIGN_LEFT, 0.0);
    cairo_restore(cr);

    const char *sec = u->connect_security[0] ?
                      u->connect_security : "Open network";
    text_draw(cr, sec, 8.3, 400, C_DIM, 0.62,
              x + MODAL_PAD, y + 63.0, ALIGN_LEFT, 0.2);

    double fx = x + MODAL_PAD;
    double fy = MODAL_FIELD_Y;
    double fw = w - MODAL_PAD * 2.0;
    double fh = MODAL_FIELD_H;

    rounded_rect(cr, fx, fy, fw, fh, 9.0);
    rgba(cr, C_TRACK, 0.92);
    cairo_fill_preserve(cr);
    rounded_rect(cr, fx, fy, fw, fh, 9.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, u->hover_connect_field || u->connect_secure ?
         C_ACCENT : C_BORDER,
         u->hover_connect_field ? 0.62 : 0.46);
    cairo_stroke(cr);

    cairo_save(cr);
    cairo_rectangle(cr, fx + 2.0, fy + 2.0, fw - 4.0, fh - 4.0);
    cairo_clip(cr);
    if (!u->connect_secure) {
        text_draw(cr, "Open network — no password required",
                  9.6, 400, C_FAINT, 0.70,
                  fx + 14.0, fy + 13.0, ALIGN_LEFT, 0.15);
    } else if (u->connect_pass[0]) {
        char masked[256];
        connect_password_mask(u->connect_pass, masked, sizeof masked);
        text_draw(cr, masked, 10.5, 500, C_FG, 0.88,
                  fx + 14.0, fy + 12.0, ALIGN_LEFT, 0.35);
    } else {
        text_draw(cr, "Network password", 9.6, 400, C_FAINT, 0.58,
                  fx + 18.0, fy + 13.0, ALIGN_LEFT, 0.12);
    }
    cairo_restore(cr);

    if (u->connect_msg[0]) {
        unsigned col = u->connect_busy ? C_ACCENT : C_DIM;
        double alpha = u->connect_busy ? 0.90 : 0.68;
        text_draw(cr, u->connect_msg, 7.9, 500, col, alpha,
                  x + MODAL_PAD, y + 151.0, ALIGN_LEFT, 0.15);
    }

    double by = MODAL_BTN_Y;
    double bh = MODAL_BTN_H;
    double bw = MODAL_BTN_W;
    double bx2 = x + w - MODAL_PAD - bw;

    rounded_rect(cr, x + MODAL_PAD, by, bw, bh, 8.0);
    rgba(cr, u->hover_connect_cancel && !u->connect_busy ?
         C_CARD_HI : C_CARD, 0.95);
    cairo_fill_preserve(cr);
    rounded_rect(cr, x + MODAL_PAD, by, bw, bh, 8.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.52);
    cairo_stroke(cr);
    text_draw(cr, "CANCEL", 8.2, 600,
              u->connect_busy ? C_FAINT : C_DIM,
              u->connect_busy ? 0.40 : 0.86,
              x + MODAL_PAD + bw / 2.0, by + 13.0,
              ALIGN_CENTER, 1.3);

    rounded_rect(cr, bx2, by, bw, bh, 8.0);
    if (u->connect_busy)
        rgba(cr, C_ACCENT, 0.20);
    else
        rgba(cr, u->hover_connect_submit ? C_ACCENT_HI : C_ACCENT, 0.94);
    cairo_fill_preserve(cr);
    rounded_rect(cr, bx2, by, bw, bh, 8.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_ACCENT, u->connect_busy ? 0.30 : 0.72);
    cairo_stroke(cr);
    text_draw(cr, u->connect_busy ? "CONNECTING…" : "CONNECT",
              8.2, 600,
              u->connect_busy ? C_ACCENT : C_ON_ACCENT,
              u->connect_busy ? 0.72 : 0.96,
              bx2 + bw / 2.0, by + 13.0,
              ALIGN_CENTER, 1.3);

    text_draw(cr, "ENTER connects · ESC cancels", 7.3, 500,
              C_FAINT, 0.48,
              x + w / 2.0, y + h - 19.0, ALIGN_CENTER, 0.35);
}

/* The caret is painted above the cached frame so blinking only redraws
 * this small overlay instead of rebuilding the whole window. */
static void paint_connect_caret(cairo_t *cr, Ui *u)
{
    if (!u->connect_open || !u->connect_secure || !u->connect_focus ||
        u->connect_busy)
        return;

    double phase = fmod(u->t - u->connect_caret_t, 1.06);
    if (phase < 0.0)
        phase += 1.06;
    if (phase >= 0.53)
        return;

    double fx = MODAL_X + MODAL_PAD;
    double fy = MODAL_FIELD_Y;
    double fw = MODAL_W - MODAL_PAD * 2.0;
    double fh = MODAL_FIELD_H;
    double text_x = fx + 14.0;

    double w = 0.0;
    if (u->connect_pass[0]) {
        char masked[256];
        connect_password_mask(u->connect_pass, masked, sizeof masked);
        w = text_width(cr, masked, 10.5, 500, 0.35);
    }

    double cx = text_x + (w > 0.0 ? w + 2.0 : 0.0);
    double max_x = fx + fw - 10.0;
    if (cx > max_x)
        cx = max_x;
    if (cx < text_x)
        cx = text_x;

    cairo_save(cr);
    cairo_rectangle(cr, fx + 2.0, fy + 2.0, fw - 4.0, fh - 4.0);
    cairo_clip(cr);
    line(cr, cx, fy + 13.0, cx, fy + 31.0, 1.4, C_ACCENT_HI, 0.95);
    cairo_restore(cr);
}

static void paint_wifi_tab(cairo_t *cr, Ui *u)
{
    paint_hero_wifi(cr, u);
    section_header(cr, u, "NETWORKS", "SCAN", 0);

    if (!u->wifi_on)
        paint_empty_state(cr, u, 1, 1, 0);
    else if (u->net_count == 0)
        paint_empty_state(cr, u, 1, 0, 0);
    else {
        cairo_save(cr);
        cairo_rectangle(cr, CONTENT_X, LIST_Y, LIST_W, LIST_VIEW_H);
        cairo_clip(cr);
        paint_wifi_list(cr, u);
        cairo_restore(cr);
        paint_list_scrollbar(cr, u);
    }
}

static void paint_bt_tab(cairo_t *cr, Ui *u)
{
    paint_hero_bt(cr, u);
    section_header(cr, u, u->bt_discovering ? "NEARBY DEVICES" :
                   "PAIRED DEVICES", u->bt_discovering ? "SCANNING" :
                   "PAIR NEW", 1);

    int total = u->bt_count + u->bt_found_count;
    if (!u->bt_on)
        paint_empty_state(cr, u, 0, 1, 0);
    else if (total == 0)
        paint_empty_state(cr, u, 0, 0, u->bt_discovering);
    else {
        cairo_save(cr);
        cairo_rectangle(cr, CONTENT_X, LIST_Y, LIST_W, LIST_VIEW_H);
        cairo_clip(cr);
        paint_bt_list(cr, u);
        cairo_restore(cr);
        paint_list_scrollbar(cr, u);
        paint_bt_adapter_card(cr, u);
    }
    paint_bt_picker(cr, u);
}

/* List rows (and their scrollbar) drawn over the cached base. The base
 * deliberately omits them (base_skip_list) so a scroll only repaints this
 * region instead of the whole window. Skipped while a modal covers the
 * list: the base already contains the modal and nothing here would show. */
static void paint_list_overlay(cairo_t *cr, Ui *u)
{
    if (u->connect_open || u->pair_open || u->bt_picker_open) return;
    cairo_save(cr);
    cairo_rectangle(cr, CONTENT_X, LIST_Y, LIST_W, LIST_VIEW_H);
    cairo_clip(cr);
    if (u->tab == TAB_WIFI)
        paint_wifi_list(cr, u);
    else
        paint_bt_list(cr, u);
    cairo_restore(cr);
    paint_list_scrollbar(cr, u);
}

/* Tab crossfade cache. During a tab switch both tab bodies are static except
 * for their slide offset and alpha, but the old path re-drew both of them into
 * fresh full-window cairo groups on every frame. Render each body once into a
 * device-pixel surface and composite those instead. mark_dirty() (any content
 * change) bumps g_tab_epoch, so a cached frame is never shown stale. */
static cairo_surface_t *g_tab_cache[2];
static int g_tab_cache_valid;
static unsigned g_tab_cache_epoch;
static unsigned g_tab_epoch = 1;
static double g_tab_cache_scale;

static void tab_cache_clear(void)
{
    if (!g_tab_cache_valid) return;
    for (int i = 0; i < 2; i++) {
        if (g_tab_cache[i]) cairo_surface_destroy(g_tab_cache[i]);
        g_tab_cache[i] = NULL;
    }
    g_tab_cache_valid = 0;
}

/* Render one tab body into a surface covering exactly the crossfade clip
 * rect, with the same user-space transform the window uses. */
static cairo_surface_t *tab_cache_render(Ui *u, int which, double scale)
{
    double x0 = CONTENT_X - 10.0, y0 = HERO_Y - 10.0;
    double w = CONTENT_W + 20.0, h = WIN_H - HERO_Y - 36.0;
    if (w <= 0.0 || h <= 0.0) return NULL;
    int pw = (int)ceil(w * scale), ph = (int)ceil(h * scale);
    if (pw <= 0 || ph <= 0) return NULL;
    cairo_surface_t *s =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
    if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(s);
        return NULL;
    }
    cairo_t *c = cairo_create(s);
    cairo_set_operator(c, CAIRO_OPERATOR_OVER);
    cairo_scale(c, scale, scale);
    cairo_translate(c, -x0, -y0);
    if (which == 0)
        paint_wifi_tab(c, u);
    else
        paint_bt_tab(c, u);
    cairo_destroy(c);
    return s;
}

static void tab_cache_blit(cairo_t *cr, cairo_surface_t *s, double scale,
                           double dx, double alpha)
{
    if (!s || alpha <= 0.0) return;
    cairo_save(cr);
    cairo_rectangle(cr, CONTENT_X - 10.0, HERO_Y - 10.0,
                    CONTENT_W + 20.0, WIN_H - HERO_Y - 36.0);
    cairo_clip(cr);
    cairo_translate(cr, CONTENT_X - 10.0 + dx, HERO_Y - 10.0);
    cairo_scale(cr, 1.0 / scale, 1.0 / scale);
    cairo_set_source_surface(cr, s, 0, 0);
    cairo_paint_with_alpha(cr, alpha);
    cairo_restore(cr);
}

static void paint_content(cairo_t *cr, Ui *u)
{
    paint_window_base(cr, u);
    paint_sidebar(cr, u);
    paint_header(cr, u);

    double mix = clampd(u->tab_mix, 0.0, 1.0);
    if (mix > 0.001 && mix < 0.999) {
        cairo_matrix_t mat;
        cairo_get_matrix(cr, &mat);
        double scale = mat.xx > 0.0 ? mat.xx : 1.0;
        if (!g_tab_cache_valid || g_tab_cache_epoch != g_tab_epoch ||
            g_tab_cache_scale != scale) {
            tab_cache_clear();
            g_tab_cache[0] = tab_cache_render(u, 0, scale);
            g_tab_cache[1] = tab_cache_render(u, 1, scale);
            g_tab_cache_epoch = g_tab_epoch;
            g_tab_cache_scale = scale;
            g_tab_cache_valid = 1;
        }
        tab_cache_blit(cr, g_tab_cache[0], scale, -10.0 * mix, 1.0 - mix);
        tab_cache_blit(cr, g_tab_cache[1], scale, 10.0 * (1.0 - mix), mix);
    } else {
        tab_cache_clear();
        cairo_save(cr);
        cairo_rectangle(cr, CONTENT_X - 10.0, HERO_Y - 10.0,
                        CONTENT_W + 20.0, WIN_H - HERO_Y - 36.0);
        cairo_clip(cr);
        if (mix < 0.999)
            paint_wifi_tab(cr, u);
        else
            paint_bt_tab(cr, u);
        cairo_restore(cr);
    }

    paint_footer(cr, u);
    paint_connect_modal(cr, u);
    paint_pair_modal(cr, u);
    cairo_restore(cr); /* window base clip */
}

/* Animated decoration that lives on top of the cached base frame. */
static void paint_ambient(cairo_t *cr, Ui *u)
{
    paint_dust(cr, u);
    paint_brand_bars(cr, u);
    paint_ornament_dots(cr, u);

    int is_wifi = (u->tab == TAB_WIFI);
    int on = is_wifi ? u->wifi_on : u->bt_on;

    cairo_save(cr);
    rounded_rect(cr, CONTENT_X, HERO_Y, CONTENT_W, HERO_H, 14.0);
    cairo_clip(cr);
    if (on) {
        double icx = CONTENT_X + 74.0;
        double icy = HERO_Y + 78.0;
        for (int i = 0; i < 2; i++) {
            double ph = fmod(u->deco_t * 0.30 + i * 0.5, 1.0);
            ring(cr, icx, icy, 48.0 + ph * 24.0, 1.1,
                 C_ACCENT, 0.085 * (1.0 - ph));
        }
    }
    hero_icon_plate(cr, u, on, is_wifi);
    cairo_restore(cr);

    section_action_ambient(cr, u, is_wifi ? 0 : 1);
}

/* ------------------------------------------------------------------ */
/*  System state                                                       */
/* ------------------------------------------------------------------ */

static int net_cmp(const void *a, const void *b)
{
    const WifiNet *x = a;
    const WifiNet *y = b;
    if (x->connected != y->connected)
        return y->connected - x->connected;
    if (x->saved != y->saved)
        return y->saved - x->saved;
    if (x->signal != y->signal)
        return y->signal - x->signal;
    return strcasecmp(x->ssid, y->ssid);
}

static NMDevice *wifi_device(NMClient *nm)
{
    if (!nm)
        return NULL;
    const GPtrArray *devices = nm_client_get_devices(nm);
    if (!devices)
        return NULL;
    for (guint i = 0; i < devices->len; i++) {
        NMDevice *dev = g_ptr_array_index(devices, i);
        if (NM_IS_DEVICE_WIFI(dev))
            return dev;
    }
    return NULL;
}

static NMActiveConnection *wifi_active_connection(NMClient *nm)
{
    if (!nm)
        return NULL;
    const GPtrArray *acs = nm_client_get_active_connections(nm);
    if (!acs)
        return NULL;
    for (guint i = 0; i < acs->len; i++) {
        NMActiveConnection *ac = g_ptr_array_index(acs, i);
        if (!g_strcmp0(nm_active_connection_get_connection_type(ac),
                       NM_SETTING_WIRELESS_SETTING_NAME))
            return ac;
    }
    return NULL;
}

static char *ssid_to_utf8(GBytes *bytes)
{
    if (!bytes)
        return NULL;
    gsize len = 0;
    const guint8 *data = g_bytes_get_data(bytes, &len);
    if (!data || len == 0)
        return NULL;
    char *ssid = nm_utils_ssid_to_utf8(data, len);
    if (ssid && !ssid[0]) {
        g_free(ssid);
        return NULL;
    }
    return ssid;
}

static gsize ap_ssid_raw(NMAccessPoint *ap, guint8 *out, gsize cap)
{
    if (!ap)
        return 0;
    GBytes *bytes = nm_access_point_get_ssid(ap);
    if (!bytes)
        return 0;
    gsize len = 0;
    const guint8 *data = g_bytes_get_data(bytes, &len);
    if (!data || len == 0 || len > cap)
        return 0;
    memcpy(out, data, len);
    return len;
}

static void ap_security_string(NMAccessPoint *ap, char *out, size_t cap)
{
    out[0] = 0;
    if (!ap)
        return;

    NM80211ApFlags flags = nm_access_point_get_flags(ap);
    NM80211ApSecurityFlags wpa = nm_access_point_get_wpa_flags(ap);
    NM80211ApSecurityFlags rsn = nm_access_point_get_rsn_flags(ap);
    NM80211ApSecurityFlags key = wpa | rsn;

    int wpa1 = (wpa & (NM_802_11_AP_SEC_KEY_MGMT_PSK |
                       NM_802_11_AP_SEC_KEY_MGMT_802_1X)) != 0;
    int wpa2 = (rsn & (NM_802_11_AP_SEC_KEY_MGMT_PSK |
                       NM_802_11_AP_SEC_KEY_MGMT_802_1X |
                       NM_802_11_AP_SEC_KEY_MGMT_EAP_SUITE_B_192)) != 0;
    int sae = (key & NM_802_11_AP_SEC_KEY_MGMT_SAE) != 0;
    int owe = (key & (NM_802_11_AP_SEC_KEY_MGMT_OWE |
                      NM_802_11_AP_SEC_KEY_MGMT_OWE_TM)) != 0;
    int eap = (key & (NM_802_11_AP_SEC_KEY_MGMT_802_1X |
                      NM_802_11_AP_SEC_KEY_MGMT_EAP_SUITE_B_192)) != 0;

    char text[40] = "";
    if (sae && wpa2)
        snprintf(text, sizeof text, "WPA2 WPA3");
    else if (sae)
        snprintf(text, sizeof text, "WPA3");
    else if (wpa1 && wpa2)
        snprintf(text, sizeof text, "WPA1 WPA2");
    else if (wpa2)
        snprintf(text, sizeof text, "WPA2");
    else if (wpa1)
        snprintf(text, sizeof text, "WPA1");
    else if (owe)
        snprintf(text, sizeof text, "OWE");
    else if (flags & NM_802_11_AP_FLAGS_PRIVACY)
        snprintf(text, sizeof text, "WEP");

    if (eap) {
        size_t len = strlen(text);
        if (len < sizeof text - 8)
            snprintf(text + len, sizeof text - len, " 802.1X");
    }
    snprintf(out, cap, "%s", text);
}

static int ap_is_sae_only(NMAccessPoint *ap)
{
    if (!ap)
        return 0;
    NM80211ApSecurityFlags key = nm_access_point_get_wpa_flags(ap) |
                                 nm_access_point_get_rsn_flags(ap);
    return (key & NM_802_11_AP_SEC_KEY_MGMT_SAE) &&
           !(key & NM_802_11_AP_SEC_KEY_MGMT_PSK);
}

static NMAccessPoint *wifi_ap_by_ssid(NMDevice *dev, const char *ssid)
{
    if (!dev || !NM_IS_DEVICE_WIFI(dev) || !ssid)
        return NULL;
    const GPtrArray *aps = nm_device_wifi_get_access_points(
        NM_DEVICE_WIFI(dev));
    if (!aps)
        return NULL;
    NMAccessPoint *best = NULL;
    int best_signal = -1;
    for (guint i = 0; i < aps->len; i++) {
        NMAccessPoint *ap = g_ptr_array_index(aps, i);
        char *cur = ssid_to_utf8(nm_access_point_get_ssid(ap));
        int match = cur && !strcmp(cur, ssid);
        g_free(cur);
        if (!match)
            continue;
        int strength = nm_access_point_get_strength(ap);
        if (strength > best_signal) {
            best = ap;
            best_signal = strength;
        }
    }
    return best;
}

static NMAccessPoint *wifi_ap_by_raw_ssid(NMDevice *dev,
                                          const guint8 *ssid, gsize len)
{
    if (!dev || !NM_IS_DEVICE_WIFI(dev) || !ssid || len == 0)
        return NULL;
    const GPtrArray *aps = nm_device_wifi_get_access_points(
        NM_DEVICE_WIFI(dev));
    if (!aps)
        return NULL;
    NMAccessPoint *best = NULL;
    int best_signal = -1;
    for (guint i = 0; i < aps->len; i++) {
        NMAccessPoint *ap = g_ptr_array_index(aps, i);
        GBytes *bytes = nm_access_point_get_ssid(ap);
        if (!bytes)
            continue;
        gsize cur_len = 0;
        const guint8 *cur = g_bytes_get_data(bytes, &cur_len);
        if (!cur || !nm_utils_same_ssid(ssid, len, cur, cur_len, FALSE))
            continue;
        int strength = nm_access_point_get_strength(ap);
        if (strength > best_signal) {
            best = ap;
            best_signal = strength;
        }
    }
    return best;
}

static void read_saved_wifi(Ui *u, NMClient *nm)
{
    u->saved_count = 0;
    u->wifi_profile[0] = 0;
    u->wifi_uuid[0] = 0;

    if (!nm)
        return;

    NMActiveConnection *wac = wifi_active_connection(nm);
    if (wac) {
        const char *id = nm_active_connection_get_id(wac);
        const char *uuid = nm_active_connection_get_uuid(wac);
        if (id)
            snprintf(u->wifi_profile, sizeof u->wifi_profile,
                     "%.95s", id);
        if (uuid)
            snprintf(u->wifi_uuid, sizeof u->wifi_uuid, "%.63s", uuid);
    }

    const GPtrArray *conns = nm_client_get_connections(nm);
    if (!conns)
        return;

    for (guint i = 0; i < conns->len && u->saved_count < MAX_SAVED; i++) {
        NMConnection *conn = g_ptr_array_index(conns, i);
        NMSettingWireless *sw = nm_connection_get_setting_wireless(conn);
        if (!sw || g_strcmp0(nm_connection_get_connection_type(conn),
                             NM_SETTING_WIRELESS_SETTING_NAME))
            continue;

        char *ssid = ssid_to_utf8(nm_setting_wireless_get_ssid(sw));
        if (!ssid)
            continue;

        const char *id = nm_connection_get_id(conn);
        const char *uuid = nm_connection_get_uuid(conn);
        if (!id)
            id = ssid;
        if (!uuid)
            uuid = "";

        SavedWifi *s = &u->saved[u->saved_count++];
        snprintf(s->name, sizeof s->name, "%.95s", id);
        snprintf(s->ssid, sizeof s->ssid, "%.95s", ssid);
        snprintf(s->uuid, sizeof s->uuid, "%.63s", uuid);
        s->active = u->wifi_uuid[0] && !strcmp(uuid, u->wifi_uuid);
        g_free(ssid);
    }
}

static int saved_wifi_index(const Ui *u, const char *ssid)
{
    int found = -1;
    for (int i = 0; i < u->saved_count; i++) {
        if (strcmp(u->saved[i].ssid, ssid))
            continue;
        if (u->saved[i].active)
            return i;
        if (found < 0)
            found = i;
    }
    return found;
}

static void apply_saved_to_net(Ui *u, WifiNet *n)
{
    int si = saved_wifi_index(u, n->ssid);
    if (si < 0)
        return;
    n->saved = 1;
    if (u->saved[si].active)
        n->connected = 1;
    snprintf(n->profile, sizeof n->profile, "%s", u->saved[si].name);
    snprintf(n->uuid, sizeof n->uuid, "%s", u->saved[si].uuid);
}

static void apply_wifi_list(Ui *u, NMClient *nm)
{
    WifiNet tmp[MAX_CANDIDATES];
    int tc = 0;
    NMDevice *dev = wifi_device(nm);
    NMAccessPoint *active = NULL;
    const GPtrArray *aps = NULL;

    if (dev) {
        NMDeviceWifi *wdev = NM_DEVICE_WIFI(dev);
        active = nm_device_wifi_get_active_access_point(wdev);
        aps = nm_device_wifi_get_access_points(wdev);
    }

    for (guint i = 0; aps && i < aps->len && tc < MAX_CANDIDATES; i++) {
        NMAccessPoint *ap = g_ptr_array_index(aps, i);
        char *ssid = ssid_to_utf8(nm_access_point_get_ssid(ap));
        if (!ssid)
            continue;

        int connected = ap == active;
        int signal = nm_access_point_get_strength(ap);
        const char *path = nm_object_get_path(NM_OBJECT(ap));
        guint8 raw[32];
        gsize raw_len = ap_ssid_raw(ap, raw, sizeof raw);

        int found = -1;
        for (int j = 0; j < tc; j++) {
            /* Distinct binary SSIDs can render to the same display string;
             * deduplicate on the real bytes, not the escaped form. */
            int same = raw_len > 0 && tmp[j].ssid_len > 0 &&
                nm_utils_same_ssid(tmp[j].ssid_raw, tmp[j].ssid_len,
                                   raw, raw_len, FALSE);
            if ((raw_len == 0 || tmp[j].ssid_len == 0) &&
                !strcmp(tmp[j].ssid, ssid))
                same = 1;
            if (same) {
                found = j;
                break;
            }
        }
        if (found >= 0) {
            WifiNet *n = &tmp[found];
            if (connected) {
                /* Prefer the BSSID we are actually associated with. */
                n->connected = 1;
                n->signal = signal;
                ap_security_string(ap, n->security, sizeof n->security);
                if (path)
                    snprintf(n->ap_path, sizeof n->ap_path, "%s", path);
            } else if (!n->connected && signal > n->signal) {
                n->signal = signal;
                ap_security_string(ap, n->security, sizeof n->security);
                if (path)
                    snprintf(n->ap_path, sizeof n->ap_path, "%s", path);
            }
            g_free(ssid);
            continue;
        }

        WifiNet *n = &tmp[tc++];
        memset(n, 0, sizeof *n);
        snprintf(n->ssid, sizeof n->ssid, "%.95s", ssid);
        /* The display string may be escaped by nm_utils_ssid_to_utf8();
         * keep the real bytes so connecting uses the actual SSID. */
        if (raw_len > 0) {
            memcpy(n->ssid_raw, raw, raw_len);
            n->ssid_len = raw_len;
        }
        n->signal = signal;
        n->connected = connected;
        ap_security_string(ap, n->security, sizeof n->security);
        if (path)
            snprintf(n->ap_path, sizeof n->ap_path, "%s", path);
        g_free(ssid);
    }

    /* Keep remembered profiles visible even when they are currently out
     * of range, so they can still be activated or forgotten. */
    for (int i = 0; i < u->saved_count && tc < MAX_CANDIDATES; i++) {
        int present = 0;
        for (int j = 0; j < tc; j++) {
            if (!strcmp(tmp[j].ssid, u->saved[i].ssid)) {
                present = 1;
                break;
            }
        }
        if (present)
            continue;

        WifiNet *n = &tmp[tc++];
        memset(n, 0, sizeof *n);
        snprintf(n->ssid, sizeof n->ssid, "%s", u->saved[i].ssid);
        snprintf(n->profile, sizeof n->profile, "%s", u->saved[i].name);
        snprintf(n->uuid, sizeof n->uuid, "%s", u->saved[i].uuid);
        n->signal = -1;
        n->saved = 1;
        n->connected = u->saved[i].active;
    }

    for (int i = 0; i < tc; i++)
        apply_saved_to_net(u, &tmp[i]);

    qsort(tmp, tc, sizeof(WifiNet), net_cmp);
    int keep = tc < MAX_NETS ? tc : MAX_NETS;
    memcpy(u->nets, tmp, sizeof(WifiNet) * (size_t)keep);
    u->net_count = keep;
    u->wifi_connected = 0;
    u->signal = 0;
    u->ssid[0] = 0;
    u->security[0] = 0;
    for (int i = 0; i < keep; i++) {
        if (tmp[i].connected) {
            u->wifi_connected = 1;
            u->signal = tmp[i].signal > 0 ? tmp[i].signal : 0;
            snprintf(u->ssid, sizeof u->ssid, "%s", tmp[i].ssid);
            snprintf(u->security, sizeof u->security, "%s",
                     tmp[i].security);
            break;
        }
    }
}

static void read_wifi(Ui *u, NMClient *nm)
{
    u->wifi_on = nm ? nm_client_wireless_get_enabled(nm) : 0;
    read_saved_wifi(u, nm);
    apply_wifi_list(u, nm);
}

static void read_ip(Ui *u, NMClient *nm)
{
    u->ip[0] = 0;
    NMDevice *dev = wifi_device(nm);
    if (!dev)
        return;
    NMIPConfig *cfg = nm_device_get_ip4_config(dev);
    if (!cfg)
        return;
    GPtrArray *addrs = nm_ip_config_get_addresses(cfg);
    if (!addrs || addrs->len == 0)
        return;
    NMIPAddress *addr = g_ptr_array_index(addrs, 0);
    const char *text = nm_ip_address_get_address(addr);
    if (text)
        snprintf(u->ip, sizeof u->ip, "%.63s", text);
}

/* ------------------------------------------------------------------ */
/*  Wayland backend                                                    */
/* ------------------------------------------------------------------ */

#define NBUFS 4
#define MAX_OUTPUTS 8
#define BTN_LEFT 0x110

typedef struct {
    struct wl_buffer *buffer;
    void *data;
    size_t size;
    int width;
    int height;
    int busy;
    int retired;
} ShmBuf;

typedef struct App App;

typedef struct {
    struct wl_output *output; /* NULL when the slot is free */
    uint32_t global_name;
    int32_t scale;
    int entered;
    App *app;
} Output;

struct App {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct zxdg_decoration_manager_v1 *deco_manager;
    struct wl_seat *seat;
    uint32_t seat_global; /* registry name of the seat we bound */
    struct wl_pointer *pointer;
    uint32_t pointer_serial;
    struct wl_keyboard *keyboard;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct xdg_toplevel_icon_manager_v1 *icon_manager;
    struct wp_cursor_shape_manager_v1 *cursor_shape_manager;
    struct wp_cursor_shape_device_v1 *cursor_shape_device;
    uint32_t cursor_shape;

    int configured;
    int dirty;

    /* One outstanding wl_surface.frame callback.  Painting is paced by the
     * compositor: at most one paint per refresh, and none while idle. */
    struct wl_callback *frame_cb;

    /* Window geometry remembered across runs.  Wayland leaves placement to
     * the compositor, so only size and maximized state are persisted. */
    int state_w;
    int state_h;
    int state_maximized;

    int scale;
    int fixed_scale;
    int has_argb;
    ShmBuf bufs[NBUFS];

    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;
    int keyboard_focused;

    Output outputs[MAX_OUTPUTS];

    Ui ui;

    NMClient *nm;
    GPtrArray *nm_wifi_devs;  /* watched Wi-Fi devices, held for cleanup */
    GCancellable *net_cancel;
    int net_pending;
    int scan_pending;

    double t0;
    double last_anim_step;   /* monotonic time of the last frame step */
    double last_draw;
    double pointer_x;
    double pointer_y;
    double resync_at;

    /* Cached static frame.  Ambient animation only redraws the dynamic
     * decoration on top of this surface, keeping idle CPU low. */
    cairo_surface_t *base;
    int base_valid;
    int base_w;
    int base_h;
    int draw_w;
    int draw_h;
    double resize_settle_at;

    /* BlueZ integration: system-bus connection and signal subscriptions. */
    GDBusConnection *bt_bus;
    GCancellable *bt_cancel;
    /* Independent BlueZ calls (discoverable, discovery, agent registration)
     * are tracked here so shutdown can detach them before cancellation. */
    GPtrArray *bt_async_ops;
    gulong bt_prop_sig;
    gulong bt_om_sig;
    gulong bt_name_sig;
    BtOp *bt_op;            /* one in-flight Bluetooth operation */
    int bt_pending;
    /* Generation counters let late async replies be ignored after the user
     * has superseded them with a newer request. */
    uint64_t discoverable_gen;
    uint64_t discovery_gen;

    /* BlueZ pairing agent and discovery scheduling. */
    guint bt_agent_id;
    int bt_agent_ok;            /* BlueZ accepted our Agent1 registration */
    GDBusNodeInfo *bt_agent_info;
    GDBusMethodInvocation *bt_agent_invocation; /* held while dialog is open */
    char bt_agent_path[128];    /* device path for the held request */
    BtAgentTrustOp *bt_agent_trust_op; /* deferred AuthorizeService reply */
    int bt_agent_display_only;  /* DisplayPinCode/Passkey: no agent reply held */
    char bt_agent_display_path[128]; /* Blueman-style notification tracking */
    uint64_t bt_agent_gen;      /* ignores stale registration callbacks */
    double bt_poll_at;          /* periodic refresh while scanning */
    double bt_refresh_at;       /* coalesced refresh after BlueZ signals */
    BtAuto bt_auto[MAX_BT_AUTO]; /* persisted auto-connect choices */
    int bt_auto_count;
    int bt_auto_migrated;       /* existing trusted devices adopted once */
    double bt_auto_at;          /* next reconnect attempt, 0 when disabled */

    int ctl_fd;
    int ctl_client_fd;
    char ctl_buf[256];
    size_t ctl_len;

    int quit;
};

/* ------------------------------------------------------------------ */
/*  Remembered window state                                            */
/* ------------------------------------------------------------------ */

#define STATE_APP "jtnetworks"

static void
state_path(char *out, size_t n)
{
    const char *base = getenv("XDG_STATE_HOME");
    if (base && *base) {
        snprintf(out, n, "%s/jt/%s.conf", base, STATE_APP);
        return;
    }
    const char *home = getenv("HOME");
    if (!home || !*home)
        home = ".";
    snprintf(out, n, "%s/.local/state/jt/%s.conf", home, STATE_APP);
}

static void
state_mkdir_p(const char *path)
{
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof tmp)
        return;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        mkdir(tmp, 0755);
        *p = '/';
    }
    mkdir(tmp, 0755);
}

static void
state_load(App *a)
{
    a->state_w = (int)WIN_W_DESIGN;
    a->state_h = (int)WIN_H_DESIGN;
    a->state_maximized = 0;

    char path[512];
    state_path(path, sizeof path);

    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return;
    FILE *f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return;
    }

    char line[256];
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "autoconnect=", 12)) {
            char adapter[24], mac[24];
            if (sscanf(line + 12, "%23s %23s", adapter, mac) != 2 ||
                !adapter[0] || !mac[0] || a->bt_auto_count >= MAX_BT_AUTO)
                continue;
            int duplicate = 0;
            for (int i = 0; i < a->bt_auto_count; i++) {
                if (!g_ascii_strcasecmp(a->bt_auto[i].adapter, adapter) &&
                    !g_ascii_strcasecmp(a->bt_auto[i].mac, mac)) {
                    duplicate = 1;
                    break;
                }
            }
            if (!duplicate) {
                snprintf(a->bt_auto[a->bt_auto_count].adapter,
                         sizeof a->bt_auto[0].adapter, "%s", adapter);
                snprintf(a->bt_auto[a->bt_auto_count].mac,
                         sizeof a->bt_auto[0].mac, "%s", mac);
                a->bt_auto_count++;
            }
            continue;
        }

        char key[64];
        int value;
        if (sscanf(line, " %63[^= \t] = %d", key, &value) != 2)
            continue;
        if (!strcmp(key, "width") && value > 0 && value <= 16384)
            a->state_w = value;
        else if (!strcmp(key, "height") && value > 0 && value <= 16384)
            a->state_h = value;
        else if (!strcmp(key, "maximized"))
            a->state_maximized = value != 0;
        else if (!strcmp(key, "auto_migrated"))
            a->bt_auto_migrated = value != 0;
    }
    fclose(f);
}

static void
state_save(App *a)
{
    if (a->state_w <= 0 || a->state_h <= 0)
        return;

    char path[512];
    state_path(path, sizeof path);

    char dir[512];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        state_mkdir_p(dir);
    }

    /* Never follow a planted symlink into an arbitrary file. */
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                  0600);
    if (fd < 0)
        return;
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        return;
    }

    fprintf(f, "width=%d\nheight=%d\nmaximized=%d\nauto_migrated=%d\n",
            a->state_w, a->state_h, a->state_maximized, a->bt_auto_migrated);
    for (int i = 0; i < a->bt_auto_count; i++)
        fprintf(f, "autoconnect=%s %s\n",
                a->bt_auto[i].adapter, a->bt_auto[i].mac);
    fclose(f);
}

static volatile sig_atomic_t g_signal_quit;

static void mark_dirty(App *a)
{
    a->dirty = 1;
    a->base_valid = 0;
    g_tab_epoch++;   /* drop any cached tab-crossfade frame */
}

static int update_hover(App *a);
static void update_cursor(App *a);

static void nm_ui_refresh(App *a)
{
    read_wifi(&a->ui, a->nm);
    read_ip(&a->ui, a->nm);
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void nm_changed_cb(NMClient *client, gpointer object,
                          gpointer user_data)
{
    (void)client;
    (void)object;
    nm_ui_refresh(user_data);
}

static void nm_prop_cb(GObject *object, GParamSpec *pspec, gpointer user_data)
{
    (void)object;
    (void)pspec;
    nm_ui_refresh(user_data);
}

/* RequestScan's async callback fires as soon as the scan is requested, not
 * when it finishes.  The AP list and last-scan property change later, so
 * those are the events that must refresh the network list. */
static void nm_wifi_device_watch(App *a, NMDevice *dev)
{
    if (!dev || !NM_IS_DEVICE_WIFI(dev))
        return;

    if (!a->nm_wifi_devs)
        a->nm_wifi_devs = g_ptr_array_new_with_free_func(g_object_unref);
    for (guint i = 0; i < a->nm_wifi_devs->len; i++)
        if (g_ptr_array_index(a->nm_wifi_devs, i) == dev)
            return;             /* already watched; avoid duplicate handlers */
    g_ptr_array_add(a->nm_wifi_devs, g_object_ref(dev));

    g_signal_connect(dev, "access-point-added",
                     G_CALLBACK(nm_changed_cb), a);
    g_signal_connect(dev, "access-point-removed",
                     G_CALLBACK(nm_changed_cb), a);
    g_signal_connect(dev, "notify::last-scan",
                     G_CALLBACK(nm_prop_cb), a);
}

static void nm_device_added_cb(NMClient *client, NMDevice *dev,
                               gpointer user_data)
{
    nm_wifi_device_watch(user_data, dev);
    nm_changed_cb(client, dev, user_data);
}

/* ------------------------------------------------------------------ */
/*  Bluetooth — BlueZ D-Bus API through GDBus                          */
/* ------------------------------------------------------------------ */

struct BtOp {
    App *a;
    int kind;               /* BT_ACTION_* or BT_OP_POWER */
    char name[96];
    char mac[32];           /* stable identity across BlueZ object replacement */
    char path[128];
    char adapter_path[128]; /* parent adapter, for Adapter1.RemoveDevice */
    char adapter_address[24]; /* stable adapter identity for auto-connect */
    int from_found;
    int pair_phase;         /* BtPairPhase while chaining a Nearby PAIR */
    int on;
};

/* Header shared by the independent one-shot BlueZ ops. Keeping them in a
 * registry lets shutdown null op->a before any callback can run, so a late
 * reply can never dereference the stack App. */
typedef struct {
    App *a;
    uint64_t gen;
} BtAsyncOp;

static void bt_async_track(App *a, BtAsyncOp *op)
{
    if (!a->bt_async_ops)
        a->bt_async_ops = g_ptr_array_new();
    g_ptr_array_add(a->bt_async_ops, op);
}

static void bt_async_untrack(App *a, BtAsyncOp *op)
{
    if (a && a->bt_async_ops)
        g_ptr_array_remove_fast(a->bt_async_ops, op);
}

static void bt_async_detach_all(App *a)
{
    if (!a->bt_async_ops)
        return;
    for (guint i = 0; i < a->bt_async_ops->len; i++) {
        BtAsyncOp *base = g_ptr_array_index(a->bt_async_ops, i);
        base->a = NULL;
    }
    g_ptr_array_set_size(a->bt_async_ops, 0);
    g_ptr_array_unref(a->bt_async_ops);
    a->bt_async_ops = NULL;
}

static void bt_ignore_cb(GObject *source, GAsyncResult *result,
                         gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    GVariant *reply = source ? g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err) : NULL;
    if (reply)
        g_variant_unref(reply);
    g_clear_error(&err);
}

/* ---- remembered device reconnects ---------------------------------- */

typedef struct {
    BtAsyncOp base;
    char path[128];
} BtAutoConnectOp;

static int bt_auto_index(App *a, const char *adapter, const char *mac)
{
    if (!adapter || !adapter[0] || !mac || !mac[0])
        return -1;
    for (int i = 0; i < a->bt_auto_count; i++) {
        if (!g_ascii_strcasecmp(a->bt_auto[i].adapter, adapter) &&
            !g_ascii_strcasecmp(a->bt_auto[i].mac, mac))
            return i;
    }
    return -1;
}

static void bt_auto_add(App *a, const char *adapter, const char *mac)
{
    if (bt_auto_index(a, adapter, mac) >= 0)
        return;
    if (a->bt_auto_count >= MAX_BT_AUTO)
        return;
    snprintf(a->bt_auto[a->bt_auto_count].adapter,
             sizeof a->bt_auto[0].adapter, "%s", adapter ? adapter : "");
    snprintf(a->bt_auto[a->bt_auto_count].mac,
             sizeof a->bt_auto[0].mac, "%s", mac ? mac : "");
    a->bt_auto_count++;
    state_save(a);
    a->bt_auto_at = mono_sec() + 1.0;
}

static void bt_auto_remove(App *a, const char *adapter, const char *mac)
{
    int idx = bt_auto_index(a, adapter, mac);
    if (idx < 0)
        return;
    memmove(&a->bt_auto[idx], &a->bt_auto[idx + 1],
            sizeof(BtAuto) * (size_t)(a->bt_auto_count - idx - 1));
    a->bt_auto_count--;
    memset(&a->bt_auto[a->bt_auto_count], 0, sizeof(BtAuto));
    state_save(a);
    if (a->bt_auto_count == 0)
        a->bt_auto_at = 0.0;
}

/* Auto-connect is deliberately quiet: no footer message or row action. It is
 * a background retry for devices this panel was told to remember. */
static void bt_auto_connect_cb(GObject *source, GAsyncResult *result,
                               gpointer data)
{
    BtAutoConnectOp *op = data;
    GError *err = NULL;
    GVariant *reply = source ? g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err) : NULL;
    if (reply)
        g_variant_unref(reply);
    g_clear_error(&err);

    /* Shutdown detaches tracked ops before cancelling, so a late reply frees
     * itself without touching the stack App. */
    if (!op->base.a) {
        g_free(op);
        return;
    }
    App *a = op->base.a;
    bt_async_untrack(a, &op->base);
    g_free(op);
}

static void bt_auto_connect_path(App *a, const char *path)
{
    BtAutoConnectOp *op = g_new0(BtAutoConnectOp, 1);
    op->base.a = a;
    snprintf(op->path, sizeof op->path, "%s", path);
    bt_async_track(a, &op->base);
    g_dbus_connection_call(a->bt_bus, BLUEZ_SERVICE, op->path,
                           BLUEZ_DEVICE_IFACE, "Connect", NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE,
                           BT_AUTO_CONNECT_TIMEOUT_MS,
                           a->bt_cancel, bt_auto_connect_cb, op);
}

static void bt_auto_run(App *a, int adopt)
{
    if (!adopt && a->bt_auto_count == 0) {
        a->bt_auto_at = 0.0;
        return;
    }
    if (!a->bt_bus || !a->ui.allow_mutation || a->bt_op ||
        a->ui.pair_open || a->ui.connect_open ||
        a->ui.wifi_action_kind != WIFI_ACTION_NONE) {
        a->bt_auto_at = mono_sec() + 5.0;
        return;
    }

    GError *err = NULL;
    GVariant *result = g_dbus_connection_call_sync(
        a->bt_bus, BLUEZ_SERVICE, BLUEZ_ROOT_PATH,
        BLUEZ_OBJECT_MANAGER_IFACE, "GetManagedObjects", NULL,
        G_VARIANT_TYPE(BLUEZ_MANAGED_OBJECTS_TYPE),
        G_DBUS_CALL_FLAGS_NONE, BT_STATE_TIMEOUT_MS, a->bt_cancel, &err);
    if (err) {
        g_clear_error(&err);
        a->bt_auto_at = mono_sec() + BT_AUTO_INTERVAL_SEC;
        return;
    }
    if (!result) {
        a->bt_auto_at = mono_sec() + BT_AUTO_INTERVAL_SEC;
        return;
    }

    char adapter_paths[MAX_BT_ADAPTERS][128];
    char adapter_addrs[MAX_BT_ADAPTERS][24];
    int adapter_powered[MAX_BT_ADAPTERS];
    int adapter_count = 0;

    GVariantIter *objects = NULL;
    const char *path;
    GVariantIter *ifaces;
    g_variant_get(result, BLUEZ_MANAGED_OBJECTS_TYPE, &objects);
    while (g_variant_iter_next(objects, "{&oa{sa{sv}}}", &path, &ifaces)) {
        const char *iface;
        GVariant *props;
        while (g_variant_iter_next(ifaces, "{&s@a{sv}}", &iface, &props)) {
            if (!g_strcmp0(iface, BLUEZ_ADAPTER_IFACE) &&
                adapter_count < MAX_BT_ADAPTERS) {
                const char *addr = NULL;
                gboolean powered = FALSE;
                g_variant_lookup(props, "Address", "&s", &addr);
                g_variant_lookup(props, "Powered", "b", &powered);
                snprintf(adapter_paths[adapter_count],
                         sizeof adapter_paths[0], "%s", path);
                snprintf(adapter_addrs[adapter_count],
                         sizeof adapter_addrs[0], "%s", addr ? addr : "");
                adapter_powered[adapter_count] = powered ? 1 : 0;
                adapter_count++;
            }
            g_variant_unref(props);
        }
        g_variant_iter_free(ifaces);
    }
    g_variant_iter_free(objects);

    int attempted[MAX_BT_AUTO];
    memset(attempted, 0, sizeof attempted);

    objects = NULL;
    g_variant_get(result, BLUEZ_MANAGED_OBJECTS_TYPE, &objects);
    while (g_variant_iter_next(objects, "{&oa{sa{sv}}}", &path, &ifaces)) {
        const char *iface;
        GVariant *props;
        while (g_variant_iter_next(ifaces, "{&s@a{sv}}", &iface, &props)) {
            if (!g_strcmp0(iface, BLUEZ_DEVICE_IFACE)) {
                const char *adapter_path = NULL;
                const char *addr = NULL;
                gboolean paired = FALSE, trusted = FALSE;
                gboolean connected = FALSE;
                g_variant_lookup(props, "Adapter", "&o", &adapter_path);
                g_variant_lookup(props, "Address", "&s", &addr);
                g_variant_lookup(props, "Paired", "b", &paired);
                g_variant_lookup(props, "Trusted", "b", &trusted);
                g_variant_lookup(props, "Connected", "b", &connected);

                int ai = -1;
                for (int i = 0; i < adapter_count; i++) {
                    if (!g_strcmp0(adapter_paths[i], adapter_path)) {
                        ai = i;
                        break;
                    }
                }
                int idx = ai < 0 ? -1 :
                          bt_auto_index(a, adapter_addrs[ai], addr);
                if (adopt) {
                    /* One-time upgrade for devices that were already trusted
                     * before this feature existed. */
                    if (ai >= 0 && adapter_addrs[ai][0] && paired && trusted)
                        bt_auto_add(a, adapter_addrs[ai], addr);
                } else if (idx >= 0 && !connected && !attempted[idx] &&
                           adapter_powered[ai] && paired && trusted) {
                    attempted[idx] = 1;
                    bt_auto_connect_path(a, path);
                }
            }
            g_variant_unref(props);
        }
        g_variant_iter_free(ifaces);
    }
    g_variant_iter_free(objects);
    g_variant_unref(result);

    if (adopt) {
        a->bt_auto_migrated = 1;
        state_save(a);
        a->bt_auto_at = mono_sec() + 2.0;
        return;
    }
    a->bt_auto_at = mono_sec() + BT_AUTO_INTERVAL_SEC;
}

/* One helper for every BlueZ Properties.Set call. */
static void bt_set_property(GDBusConnection *bus, GCancellable *cancel,
                            const char *path, const char *iface,
                            const char *prop, GVariant *value,
                            GAsyncReadyCallback cb, gpointer data)
{
    if (!bus || !path[0]) {
        if (cb)
            cb(NULL, NULL, data);
        return;
    }
    g_dbus_connection_call(bus, BLUEZ_SERVICE, path,
                           BLUEZ_PROPERTIES_IFACE, "Set",
                           g_variant_new("(ssv)", iface, prop, value),
                           NULL, G_DBUS_CALL_FLAGS_NONE,
                           BT_SET_TIMEOUT_MS, cancel, cb, data);
}

static DevKind guess_kind(const char *name)
{
    if (strcasestr(name, "controller") || strcasestr(name, "gamepad"))
        return DEV_GAMEPAD;
    if (strcasestr(name, "keyboard"))
        return DEV_KEYBOARD;
    if (strcasestr(name, "mouse"))
        return DEV_MOUSE;
    if (strcasestr(name, "buds") || strcasestr(name, "pods") ||
        strcasestr(name, "earbud"))
        return DEV_EARBUDS;
    if (strcasestr(name, "head") || strcasestr(name, "wh-") ||
        strcasestr(name, "xm"))
        return DEV_HEADPHONES;
    return DEV_GENERIC;
}

/* BlueZ reports a device's type via the Icon property.  Use it when the
 * friendly Name is not available yet (common for freshly discovered LE
 * devices), so rows show a readable label instead of just a MAC address. */
static DevKind guess_kind_icon(const char *icon)
{
    if (!icon || !icon[0])
        return DEV_GENERIC;
    if (strcasestr(icon, "gaming") || strcasestr(icon, "controller"))
        return DEV_GAMEPAD;
    if (strcasestr(icon, "keyboard"))
        return DEV_KEYBOARD;
    if (strcasestr(icon, "mouse"))
        return DEV_MOUSE;
    if (strcasestr(icon, "headphone") || strcasestr(icon, "headset"))
        return DEV_HEADPHONES;
    return DEV_GENERIC;
}

/* BlueZ often fills Name/Alias with the device address itself for devices
 * it has not resolved yet.  The formatting may differ from the Address
 * property (upper/lower case, '-' instead of ':', no separators, or a
 * "dev_" prefix), so an exact strcmp() against addr is not enough.  Treat
 * any 6-octet hexadecimal string as "no friendly name available". */
static int is_mac_like(const char *s)
{
    if (!s || !s[0])
        return 0;
    if (!g_ascii_strncasecmp(s, "dev_", 4))
        s += 4;
    int digits = 0;
    int had_sep = 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (g_ascii_isxdigit(c)) {
            digits++;
            had_sep = 0;
        } else if (c == ':' || c == '-' || c == '_') {
            /* Separators must sit between octets, never back-to-back. */
            if (had_sep || digits == 0 || (digits % 2) != 0)
                return 0;
            had_sep = 1;
        } else {
            return 0;
        }
    }
    return digits == 12;
}

/* Pick the best human-readable name BlueZ exposes for a device.  Alias
 * usually mirrors Name, but for unpaired devices the Name may be missing
 * (or just be the MAC address) until services are resolved, so fall back to
 * the icon-derived type instead of showing a MAC as the row title. */
static const char *bt_device_name(const char *name, const char *alias,
                                  const char *addr, const char *icon)
{
    (void)addr;  /* is_mac_like() recognizes every formatting variant */
    if (name && name[0] && !is_mac_like(name))
        return name;
    if (alias && alias[0] && !is_mac_like(alias))
        return alias;
    DevKind kind = guess_kind(name ? name : "");
    if (kind == DEV_GENERIC)
        kind = guess_kind(alias ? alias : "");
    if (kind == DEV_GENERIC)
        kind = guess_kind_icon(icon);
    if (kind != DEV_GENERIC)
        return dev_kind_name(kind);
    return "Nearby device";
}

/* BlueZ can expose the same physical device twice (for example a BR/EDR
 * bonded record and a fresh LE discovery record). Collapse those by MAC so a
 * search does not show one device as both Paired and Nearby. */
static int bt_dev_index(const BtDev *arr, int count, const char *mac)
{
    if (!mac || !mac[0])
        return -1;
    for (int i = 0; i < count; i++)
        if (!g_ascii_strcasecmp(arr[i].mac, mac))
            return i;
    return -1;
}

static void bt_dev_drop(BtDev *arr, int *count, int idx)
{
    if (idx < 0 || idx >= *count)
        return;
    memmove(&arr[idx], &arr[idx + 1],
            sizeof(BtDev) * (size_t)(*count - idx - 1));
    memset(&arr[*count - 1], 0, sizeof(BtDev));
    (*count)--;
}

/* BlueZ/ObjectManager does not promise a stable object order. Reuse the
 * previous Nearby order by MAC and append only genuinely new devices, so a
 * row does not move under the pointer while someone is aiming at CONNECT.
 * Known rows still get their latest path/name/kind from BlueZ. */
static void bt_found_stable_order(Ui *u, BtDev *found, int fc)
{
    BtDev ordered[MAX_BT_FOUND];
    int oc = 0;

    for (int i = 0; i < u->bt_found_count && oc < MAX_BT_FOUND; i++) {
        int j = bt_dev_index(found, fc, u->bt_found[i].mac);
        if (j < 0)
            continue;                 /* device went away */
        ordered[oc++] = found[j];
        found[j].mac[0] = 0;          /* consumed; won't be appended as new */
    }

    for (int i = 0; i < fc && oc < MAX_BT_FOUND; i++) {
        if (!found[i].mac[0])
            continue;                 /* already carried over above */
        ordered[oc++] = found[i];
    }

    memcpy(found, ordered, sizeof(BtDev) * (size_t)oc);
    for (int i = oc; i < fc; i++)
        memset(&found[i], 0, sizeof(BtDev));
}

/* BlueZ reports a device's parent adapter as the Device1.Adapter property.
 * Fall back to the object path prefix (and finally "/dev_" truncation) for
 * older or partial property sets. */
static void bt_device_adapter_path(const Ui *u, const char *path,
                                   const char *property,
                                   char *out, size_t n)
{
    if (!out || n == 0)
        return;
    out[0] = 0;
    if (!path)
        return;
    if (property && property[0]) {
        snprintf(out, n, "%s", property);
        return;
    }
    for (int i = 0; i < u->adapter_count; i++) {
        size_t len = strlen(u->adapters[i].path);
        if (len > 0 && !strncmp(path, u->adapters[i].path, len) &&
            path[len] == '/') {
            snprintf(out, n, "%s", u->adapters[i].path);
            return;
        }
    }
    const char *dev = strstr(path, "/dev_");
    if (dev && dev > path) {
        size_t len = (size_t)(dev - path);
        if (len >= n)
            len = n - 1;
        memcpy(out, path, len);
        out[len] = 0;
    }
}

static int bt_adapter_cmp(const void *x, const void *y)
{
    const BtAdapter *a = x;
    const BtAdapter *b = y;
    return g_ascii_strcasecmp(a->id, b->id);
}

/* GetManagedObjects gives us every adapter and device in one D-Bus round trip.
 * Adapters are collected first so the device pass can filter to the adapter
 * the user selected; the selected adapter is then mirrored into the existing
 * bt_* fields used by the actions and header. */
static void read_bt(Ui *u, GDBusConnection *bus, GCancellable *cancel)
{
    if (!bus)
        return;

    GError *err = NULL;
    GVariant *result = g_dbus_connection_call_sync(
        bus, BLUEZ_SERVICE, BLUEZ_ROOT_PATH,
        BLUEZ_OBJECT_MANAGER_IFACE, "GetManagedObjects", NULL,
        G_VARIANT_TYPE(BLUEZ_MANAGED_OBJECTS_TYPE),
        G_DBUS_CALL_FLAGS_NONE, BT_STATE_TIMEOUT_MS, cancel, &err);
    if (err) {
        g_clear_error(&err);
        return;
    }
    if (!result)
        return;

    BtAdapter adapters[MAX_BT_ADAPTERS];
    memset(adapters, 0, sizeof adapters);
    int ac = 0;

    GVariantIter *objects = NULL;
    g_variant_get(result, BLUEZ_MANAGED_OBJECTS_TYPE, &objects);
    const char *path;
    GVariantIter *ifaces;
    /* Borrowed (&o/&s) strings avoid a free on every BlueZ signal. */
    while (g_variant_iter_next(objects, "{&oa{sa{sv}}}", &path, &ifaces)) {
        const char *iface;
        GVariant *props;
        while (g_variant_iter_next(ifaces, "{&s@a{sv}}", &iface, &props)) {
            if (!g_strcmp0(iface, BLUEZ_ADAPTER_IFACE) &&
                ac < MAX_BT_ADAPTERS) {
                BtAdapter *ad = &adapters[ac++];
                const char *name = NULL;
                const char *address = NULL;
                gboolean powered = FALSE, discoverable = FALSE;
                gboolean discovering = FALSE;
                snprintf(ad->path, sizeof ad->path, "%s", path);
                const char *slash = strrchr(path, '/');
                if (slash && slash[1])
                    snprintf(ad->id, sizeof ad->id, "%s", slash + 1);
                g_variant_lookup(props, "Address", "&s", &address);
                snprintf(ad->address, sizeof ad->address, "%s",
                         address ? address : "");
                g_variant_lookup(props, "Powered", "b", &powered);
                g_variant_lookup(props, "Discoverable", "b", &discoverable);
                g_variant_lookup(props, "Discovering", "b", &discovering);
                /* Prefer the user-set Alias, then BlueZ's Name. */
                if (g_variant_lookup(props, "Name", "&s", &name) && name)
                    snprintf(ad->name, sizeof ad->name, "%s", name);
                name = NULL;
                if (g_variant_lookup(props, "Alias", "&s", &name) &&
                    name && name[0])
                    snprintf(ad->name, sizeof ad->name, "%s", name);
                ad->powered = powered ? 1 : 0;
                ad->discoverable = discoverable ? 1 : 0;
                ad->discovering = discovering ? 1 : 0;
            }
            g_variant_unref(props);
        }
        g_variant_iter_free(ifaces);
    }
    g_variant_iter_free(objects);

    qsort(adapters, (size_t)ac, sizeof adapters[0], bt_adapter_cmp);
    int sel = -1;
    for (int i = 0; i < ac; i++)
        if (!g_strcmp0(adapters[i].path, u->adapter_sel_path)) {
            sel = i;
            break;
        }
    if (sel < 0) {
        /* First use prefers a powered adapter; later refreshes keep the
         * user's choice even if it is powered off. */
        for (int i = 0; i < ac; i++)
            if (adapters[i].powered) {
                sel = i;
                break;
            }
        if (sel < 0 && ac > 0)
            sel = 0;
    }
    memcpy(u->adapters, adapters, sizeof(BtAdapter) * (size_t)ac);
    u->adapter_count = ac;
    u->adapter_sel = sel;
    if (sel >= 0)
        snprintf(u->adapter_sel_path, sizeof u->adapter_sel_path,
                 "%s", u->adapters[sel].path);
    else
        u->adapter_sel_path[0] = 0;
    const char *sel_path = sel >= 0 ? u->adapters[sel].path : "";
    int selected_discovering = sel >= 0 ? u->adapters[sel].discovering : 0;

    BtDev tmp[MAX_BT];
    BtDev found[MAX_BT_FOUND];
    memset(tmp, 0, sizeof tmp);
    memset(found, 0, sizeof found);
    int tc = 0;
    int fc = 0;
    int total = 0;

    objects = NULL;
    g_variant_get(result, BLUEZ_MANAGED_OBJECTS_TYPE, &objects);
    while (g_variant_iter_next(objects, "{&oa{sa{sv}}}", &path, &ifaces)) {
        const char *iface;
        GVariant *props;
        while (g_variant_iter_next(ifaces, "{&s@a{sv}}", &iface, &props)) {
            if (!g_strcmp0(iface, BLUEZ_DEVICE_IFACE)) {
                const char *adapter_prop = NULL;
                char dev_adapter[128];
                g_variant_lookup(props, "Adapter", "&o", &adapter_prop);
                bt_device_adapter_path(u, path, adapter_prop,
                                       dev_adapter, sizeof dev_adapter);
                if (!sel_path[0] || g_strcmp0(dev_adapter, sel_path)) {
                    g_variant_unref(props);
                    continue;
                }

                gboolean paired = FALSE, bonded = FALSE;
                gboolean connected = FALSE, trusted = FALSE;
                const char *addr = NULL, *addr_type = NULL;
                const char *name = NULL, *dev_alias = NULL;
                const char *icon = NULL;
                g_variant_lookup(props, "Paired", "b", &paired);
                g_variant_lookup(props, "Bonded", "b", &bonded);
                g_variant_lookup(props, "Connected", "b", &connected);
                g_variant_lookup(props, "Trusted", "b", &trusted);
                g_variant_lookup(props, "Address", "&s", &addr);
                g_variant_lookup(props, "AddressType", "&s", &addr_type);
                g_variant_lookup(props, "Name", "&s", &name);
                g_variant_lookup(props, "Alias", "&s", &dev_alias);
                g_variant_lookup(props, "Icon", "&s", &icon);
                if (addr && addr[0]) {
                    const char *shown =
                        bt_device_name(name, dev_alias, addr, icon);
                    /* Some LE peripherals connect without ever becoming
                     * Paired. Keep those rows too; otherwise a connected
                     * device disappears once discovery stops. */
                    if (paired || bonded || connected) {
                        int idx = bt_dev_index(tmp, tc, addr);
                        if (idx >= 0) {
                            /* Same device via another BlueZ bearer/path: keep
                             * one row and merge the useful state. */
                            tmp[idx].connected |= connected ? 1 : 0;
                            tmp[idx].trusted |= trusted ? 1 : 0;
                        } else {
                            total++;
                            if (tc < MAX_BT) {
                                BtDev *d = &tmp[tc++];
                                snprintf(d->name, sizeof d->name, "%s", shown);
                                snprintf(d->mac, sizeof d->mac, "%s", addr);
                                snprintf(d->addr_type, sizeof d->addr_type,
                                         "%s", addr_type ? addr_type : "public");
                                snprintf(d->path, sizeof d->path, "%s", path);
                                snprintf(d->adapter_path,
                                         sizeof d->adapter_path, "%s", sel_path);
                                snprintf(d->adapter_address,
                                         sizeof d->adapter_address, "%s",
                                         u->adapters[sel].address);
                                d->kind = guess_kind(d->name);
                                if (d->kind == DEV_GENERIC)
                                    d->kind = guess_kind_icon(icon);
                                d->connected = connected ? 1 : 0;
                                d->trusted = trusted ? 1 : 0;
                            }
                        }
                        /* Do not also offer it as a Nearby duplicate. */
                        int f = bt_dev_index(found, fc, addr);
                        if (f >= 0)
                            bt_dev_drop(found, &fc, f);
                    } else if (selected_discovering && fc < MAX_BT_FOUND &&
                               bt_dev_index(tmp, tc, addr) < 0 &&
                               bt_dev_index(found, fc, addr) < 0) {
                        /* While discovery is active, keep the unpaired,
                         * unconnected devices BlueZ has seen so they can
                         * be offered as CONNECT / PAIR rows. */
                        BtDev *d = &found[fc++];
                        snprintf(d->name, sizeof d->name, "%s", shown);
                        snprintf(d->mac, sizeof d->mac, "%s", addr);
                        snprintf(d->addr_type, sizeof d->addr_type,
                                 "%s", addr_type ? addr_type : "public");
                        snprintf(d->path, sizeof d->path, "%s", path);
                        snprintf(d->adapter_path, sizeof d->adapter_path,
                                 "%s", sel_path);
                        snprintf(d->adapter_address,
                                 sizeof d->adapter_address, "%s",
                                 u->adapters[sel].address);
                        d->kind = guess_kind(d->name);
                        if (d->kind == DEV_GENERIC)
                            d->kind = guess_kind_icon(icon);
                    }
                }
            }
            g_variant_unref(props);
        }
        g_variant_iter_free(ifaces);
    }
    g_variant_iter_free(objects);
    g_variant_unref(result);

    if (sel >= 0) {
        /* Keep the optimistic state while our own one-shot write is in flight;
         * GetManagedObjects can otherwise read the old value and flip the stat
         * back before the Set reply arrives. */
        if (!u->bt_power_pending)
            u->bt_on = u->adapters[sel].powered ? 1 : 0;
        if (!u->bt_discoverable_pending)
            u->bt_discoverable = u->adapters[sel].discoverable ? 1 : 0;
        /* BlueZ stops discovery on its own timeout (or another client can
         * stop it). Trust the property; ignore it while our own Start/Stop
         *Discovery call is in flight. */
        if (!u->bt_discovery_pending && !u->bt_discovery_stopping)
            u->bt_discovering = selected_discovering ? 1 : 0;
        snprintf(u->bt_adapter_id, sizeof u->bt_adapter_id, "%s",
                 u->adapters[sel].id);
        snprintf(u->bt_name, sizeof u->bt_name, "%s",
                 u->adapters[sel].name[0] ? u->adapters[sel].name : "BlueZ");
        snprintf(u->bt_adapter_path, sizeof u->bt_adapter_path, "%s",
                 u->adapters[sel].path);
    } else {
        u->bt_on = 0;
        u->bt_discoverable = 0;
        u->bt_discovering = 0;
        u->bt_power_pending = 0;
        u->bt_discoverable_pending = 0;
        u->bt_adapter_id[0] = 0;
        u->bt_name[0] = 0;
        u->bt_adapter_path[0] = 0;
    }

    memcpy(u->bt, tmp, sizeof(BtDev) * (size_t)tc);
    u->bt_count = tc;
    u->bt_paired_total = total;

    if (u->bt_found_hold || mono_sec() < u->bt_found_hold_until) {
        /* A Nearby action may have stopped discovery and BlueZ may already
         * have removed the temporary random-address object. Keep the row
         * snapshot until the method call finishes, but drop anything that
         * has since become a real paired/connected row. */
        for (int i = u->bt_found_count - 1; i >= 0; i--)
            if (bt_dev_index(tmp, tc, u->bt_found[i].mac) >= 0)
                bt_dev_drop(u->bt_found, &u->bt_found_count, i);
    } else if (u->bt_discovering) {
        bt_found_stable_order(u, found, fc);
        memcpy(u->bt_found, found, sizeof(BtDev) * (size_t)fc);
        u->bt_found_count = fc;
    } else {
        u->bt_found_count = 0;
    }
}

static void sys_refresh(Ui *u, NMClient *nm, GDBusConnection *bus,
                        GCancellable *cancel)
{
    read_wifi(u, nm);
    read_ip(u, nm);
    read_bt(u, bus, cancel);
}

/* BLE devices emit a steady stream of RSSI/ManufacturerData changes while
 * scanning. Only properties that can change a row or the adapter state need
 * a full read, so ignore advertisement noise before it reaches the loop. */
static int bt_property_matters(const char *iface, const char *prop)
{
    if (!prop)
        return 0;
    if (!g_strcmp0(iface, BLUEZ_ADAPTER_IFACE))
        return !g_strcmp0(prop, "Powered") ||
               !g_strcmp0(prop, "Discoverable") ||
               !g_strcmp0(prop, "Discovering") ||
               !g_strcmp0(prop, "Name") ||
               !g_strcmp0(prop, "Alias");
    if (!g_strcmp0(iface, BLUEZ_DEVICE_IFACE))
        return !g_strcmp0(prop, "Paired") ||
               !g_strcmp0(prop, "Bonded") ||
               !g_strcmp0(prop, "Connected") ||
               !g_strcmp0(prop, "Trusted") ||
               !g_strcmp0(prop, "Address") ||
               !g_strcmp0(prop, "Name") ||
               !g_strcmp0(prop, "Alias") ||
               !g_strcmp0(prop, "Icon");
    return 0;
}

static int bt_params_matter(const char *signal, GVariant *params)
{
    if (!params)
        return 0;
    if (g_strcmp0(signal, "PropertiesChanged"))
        return 1;   /* InterfacesAdded / InterfacesRemoved add or remove devices. */

    const char *iface = NULL, *prop = NULL;
    GVariantIter *changed = NULL, *invalidated = NULL;
    GVariant *value = NULL;
    int matters = 0;

    g_variant_get(params, "(&sa{sv}as)", &iface, &changed, &invalidated);
    while (!matters && g_variant_iter_next(changed, "{&sv}", &prop, &value)) {
        matters = bt_property_matters(iface, prop);
        g_variant_unref(value);
    }
    if (!matters)
        matters = g_variant_iter_next(invalidated, "&s", &prop);
    g_variant_iter_free(changed);
    g_variant_iter_free(invalidated);
    return matters;
}

/* Blueman closes a DisplayPinCode/DisplayPasskey notification as soon as the
 * device becomes Paired or disconnects. BlueZ does not reliably send Agent1.Cancel
 * for those display-only calls, so watch the same device properties here. Only
 * display popups are touched: a held confirmation/pin request must wait for the
 * user or BlueZ's own Cancel/Release. */
static void bt_agent_maybe_close_display(App *a, const char *signal,
                                         const char *path, GVariant *params)
{
    if (!a->bt_agent_display_only || !a->ui.pair_open ||
        !a->bt_agent_display_path[0] || !path ||
        strcmp(path, a->bt_agent_display_path))
        return;
    if (!g_strcmp0(signal, "InterfacesRemoved")) {
        bt_agent_close_display(a);
        return;
    }
    if (g_strcmp0(signal, "PropertiesChanged") || !params)
        return;

    const char *iface = NULL, *prop = NULL;
    GVariantIter *changed = NULL, *invalidated = NULL;
    GVariant *value = NULL;
    int close = 0;

    g_variant_get(params, "(&sa{sv}as)", &iface, &changed, &invalidated);
    if (!g_strcmp0(iface, BLUEZ_DEVICE_IFACE)) {
        while (g_variant_iter_next(changed, "{&sv}", &prop, &value)) {
            if (!g_strcmp0(prop, "Paired")) {
                gboolean paired = FALSE;
                g_variant_get(value, "b", &paired);
                if (paired)
                    close = 1;
            } else if (!g_strcmp0(prop, "Connected")) {
                gboolean connected = TRUE;
                g_variant_get(value, "b", &connected);
                if (!connected)
                    close = 1;
            }
            g_variant_unref(value);
        }
    }
    g_variant_iter_free(changed);
    g_variant_iter_free(invalidated);
    if (close)
        bt_agent_close_display(a);
}

/* BlueZ property/object signals keep the panel in sync with changes made
 * outside it, like libnm's signals do for Wi-Fi. A burst of changes schedules
 * one refresh on the next loop step instead of a synchronous D-Bus read per
 * signal. */
static void bt_signal_cb(GDBusConnection *bus, const char *sender,
                         const char *path, const char *iface,
                         const char *signal, GVariant *params,
                         gpointer user_data)
{
    (void)bus; (void)sender; (void)path; (void)iface;
    App *a = user_data;

    bt_agent_maybe_close_display(a, signal, path, params);

    if (!g_strcmp0(signal, "NameOwnerChanged") && params) {
        const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
        g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
        (void)name; (void)old_owner;
        if (!new_owner || !new_owner[0]) {
            /* BlueZ went away: fall back to the off/empty state. */
            a->ui.bt_on = 0;
            a->ui.bt_count = 0;
            a->ui.bt_paired_total = 0;
            a->ui.bt_found_count = 0;
            a->ui.bt_found_hold = 0;
            a->ui.bt_found_hold_until = 0.0;
            a->ui.bt_discovering = 0;
            a->ui.bt_discovery_pending = 0;
            a->ui.bt_discovery_stopping = 0;
            a->ui.bt_power_pending = 0;
            a->ui.bt_discoverable_pending = 0;
            a->discovery_gen++;
            a->discoverable_gen++;
            a->bt_poll_at = 0.0;
            a->bt_refresh_at = 0.0;
            a->ui.bt_adapter_path[0] = 0;
            a->ui.bt_adapter_id[0] = 0;
            a->ui.bt_name[0] = 0;
            a->ui.adapter_count = 0;
            a->ui.adapter_sel = -1;
            a->ui.adapter_sel_path[0] = 0;
            a->ui.bt_picker_open = 0;
            a->ui.bt_picker_from_card = 0;
            a->ui.bt_picker_item = -1;
            a->ui.bt_picker_key_item = -1;
            /* BlueZ no longer owns the agent path. Drop our local object and
             * readiness flag too, so a failed action reports "agent
             * unavailable" instead of asking for a code nobody can receive. */
            bt_agent_unregister(a);
            update_hover(a);
            update_cursor(a);
            mark_dirty(a);
            return;
        }
        /* BlueZ restarted: re-register our pairing agent. */
        bt_agent_unregister(a);
        bt_agent_register(a);
        if (a->bt_auto_count > 0 || !a->bt_auto_migrated)
            a->bt_auto_at = mono_sec() + 2.0;
    }

    if (!bt_params_matter(signal, params))
        return;

    a->bt_refresh_at = mono_sec() + 0.12;
}

static int bt_op_live(BtOp *op)
{
    return op && op->a && op->a->bt_op == op;
}

static void bt_op_detach(App *a)
{
    BtOp *op = a->bt_op;
    if (!op)
        return;
    if (op->from_found) {
        a->ui.bt_found_hold = 0;
        a->ui.bt_found_hold_until = mono_sec() + 2.0;
    }
    if (op->kind == BT_OP_POWER)
        a->ui.bt_power_pending = 0;
    op->a = NULL;           /* the async callback frees the orphaned op */
    a->bt_op = NULL;
    if (a->bt_pending > 0)
        a->bt_pending--;
}

static void bt_finish_op(BtOp *op, int ok, const char *detail)
{
    App *a = op->a;
    Ui *u = &a->ui;
    int kind = op->kind;

    /* Never cancel a held agent prompt here. Device1.Connect can return while
     * BlueZ is still asking for service authorization, so answering Canceled
     * from this callback turns a valid keyboard connection into
     * AuthenticationCanceled. BlueZ sends Agent1.Cancel/Release when a held
     * prompt really needs to go away. Display-only popups are notifications,
     * so Blueman-style they can close when their operation completes. */
    bt_agent_close_display(a);

    if (a->bt_op == op)
        a->bt_op = NULL;
    if (a->bt_pending > 0)
        a->bt_pending--;

    if (ok && kind != BT_OP_POWER) {
        /* Remember devices this panel successfully pairs, trusts, or connects.
         * An explicit disconnect/forget is the opt-out. */
        if ((kind == BT_ACTION_CONNECT && !op->from_found) ||
            kind == BT_ACTION_TRUST)
            bt_auto_add(a, op->adapter_address, op->mac);
        else if (kind == BT_ACTION_DISCONNECT || kind == BT_ACTION_FORGET)
            bt_auto_remove(a, op->adapter_address, op->mac);
    }

    if (kind == BT_OP_POWER) {
        if (!ok) {
            u->bt_on = !op->on;
            u->bt_msg_ok = 0;
            snprintf(u->bt_msg, sizeof u->bt_msg, "Failed: %.145s",
                     detail ? detail : "Could not change Bluetooth power.");
            u->bt_msg_t = u->t;
        }
    } else if (ok) {
        u->bt_msg_ok = 1;
        if (kind == BT_ACTION_DISCONNECT)
            snprintf(u->bt_msg, sizeof u->bt_msg, "Disconnected from %s",
                     op->name);
        else if (kind == BT_ACTION_FORGET)
            snprintf(u->bt_msg, sizeof u->bt_msg, "Forgot %s", op->name);
        else if (kind == BT_ACTION_TRUST)
            snprintf(u->bt_msg, sizeof u->bt_msg, "Trusted %s", op->name);
        else if (kind == BT_ACTION_PAIR)
            snprintf(u->bt_msg, sizeof u->bt_msg,
                     op->from_found ? "Paired, trusted, and connected to %s" :
                                      "Paired with %s", op->name);
        else
            snprintf(u->bt_msg, sizeof u->bt_msg, "Connected to %s", op->name);
        u->bt_msg_t = u->t;
    } else if (detail && !detail[0]) {
        /* Blueman does not show a connection failure for a canceled attempt.
         * Keep the previous footer text instead of adding AuthenticationCanceled. */
        u->bt_msg[0] = 0;
    } else if (detail && strcasestr(detail, "AuthenticationFailed")) {
        /* No popup plus auth failure means BlueZ had no usable Agent1 from us.
         * Otherwise a keyboard usually needs the displayed code typed on the
         * keyboard itself before BlueZ times out the pairing. */
        u->bt_msg_ok = 0;
        if (!a->bt_agent_ok)
            snprintf(u->bt_msg, sizeof u->bt_msg,
                     "Auth failed: pairing agent unavailable; restart Bluetooth.");
        else
            snprintf(u->bt_msg, sizeof u->bt_msg,
                     "Auth failed: type the shown code on the keyboard, press Enter there.");
        u->bt_msg_t = u->t;
    } else {
        u->bt_msg_ok = 0;
        snprintf(u->bt_msg, sizeof u->bt_msg, "Failed: %.145s",
                 detail ? detail : "Could not update the device.");
        u->bt_msg_t = u->t;
    }

    u->bt_action_kind = BT_ACTION_NONE;
    u->bt_action_row = -1;
    if (op->from_found) {
        u->bt_found_hold = 0;
        u->bt_found_hold_until = mono_sec() + 2.0;
    }
    a->resync_at = mono_sec() + (ok ? 0.35 : 1.0);
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
    g_free(op);
}

static void bt_power_cb(GObject *source, GAsyncResult *result, gpointer data)
{
    BtOp *op = data;
    if (!bt_op_live(op)) {
        g_free(op);
        return;
    }
    GError *err = NULL;
    GVariant *reply = source ? g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err) : NULL;
    char msg[256] = { 0 };
    if (err)
        snprintf(msg, sizeof msg, "%s", err->message);
    g_clear_error(&err);
    if (reply)
        g_variant_unref(reply);
    op->a->ui.bt_power_pending = 0;
    if (!msg[0])
        op->a->ui.bt_on = op->on;
    bt_finish_op(op, !msg[0], msg[0] ? msg : NULL);
}

static void bt_launch_op(App *a, BtOp *op);
static void bt_action_cb(GObject *source, GAsyncResult *result, gpointer data);

/* A PAIR click on a new device is one user action, but BlueZ needs three calls.
 * These are the same one-shot Device1/Properties calls Blueman uses; the panel
 * folds its separate Pair/Trust/Connect steps into one button. Keeping the same
 * BtOp lets a cancel abort the whole chain. */
static void bt_op_refresh_path(App *a, BtOp *op)
{
    Ui *u = &a->ui;
    BtDev *d = NULL;
    int i = bt_dev_index(u->bt, u->bt_count, op->mac);
    if (i >= 0)
        d = &u->bt[i];
    if (!d && op->from_found) {
        i = bt_dev_index(u->bt_found, u->bt_found_count, op->mac);
        if (i >= 0)
            d = &u->bt_found[i];
    }
    if (!d)
        return;
    if (d->path[0])
        snprintf(op->path, sizeof op->path, "%s", d->path);
    if (d->adapter_path[0])
        snprintf(op->adapter_path, sizeof op->adapter_path, "%s",
                 d->adapter_path);
}

static int bt_pair_next_phase(App *a, BtOp *op)
{
    if (!bt_op_live(op))
        return 0;
    /* BlueZ may replace an advertising object with a bonded one between the
     * three Pair/Trust/Connect calls. Resolve by MAC before each step so a
     * later phase never targets a stale object path. */
    bt_op_refresh_path(a, op);

    if (op->pair_phase == BT_PAIR_PHASE_PAIR) {
        op->pair_phase = BT_PAIR_PHASE_TRUST;
        bt_set_property(a->bt_bus, a->bt_cancel, op->path,
                        BLUEZ_DEVICE_IFACE, "Trusted",
                        g_variant_new_boolean(TRUE), bt_action_cb, op);
        return 1;
    } else if (op->pair_phase == BT_PAIR_PHASE_TRUST) {
        op->pair_phase = BT_PAIR_PHASE_CONNECT;
        g_dbus_connection_call(a->bt_bus, BLUEZ_SERVICE, op->path,
                               BLUEZ_DEVICE_IFACE, "Connect", NULL, NULL,
                               G_DBUS_CALL_FLAGS_NONE, BT_CONNECT_TIMEOUT_MS,
                               a->bt_cancel, bt_action_cb, op);
        return 1;
    }
    return 0;
}

/* Blueman treats canceled connection attempts as a normal outcome and does not
 * put the D-Bus Canceled text in its infobar. Do the same so an explicit reject
 * does not leave a misleading "AuthenticationCanceled" failure in the footer. */
static int bt_is_cancel_error(const char *msg)
{
    return msg && (strcasestr(msg, "canceled") || strcasestr(msg, "cancelled"));
}

static void bt_action_cb(GObject *source, GAsyncResult *result, gpointer data)
{
    BtOp *op = data;
    if (!bt_op_live(op)) {
        g_free(op);
        return;
    }
    GError *err = NULL;
    GVariant *reply = source ? g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err) : NULL;
    char msg[256] = { 0 };
    int canceled = err && bt_is_cancel_error(err->message);
    int pair_connect_phase = op->kind == BT_ACTION_PAIR &&
                             op->pair_phase == BT_PAIR_PHASE_CONNECT;
    if (err && !canceled &&
        !(op->kind == BT_ACTION_PAIR &&
          op->pair_phase == BT_PAIR_PHASE_PAIR &&
          strcasestr(err->message, "AlreadyExists")) &&
        !((op->kind == BT_ACTION_CONNECT || pair_connect_phase) &&
          strcasestr(err->message, "AlreadyConnected")))
        snprintf(msg, sizeof msg, "%s", err->message);
    g_clear_error(&err);
    if (reply)
        g_variant_unref(reply);

    if (canceled) {
        bt_finish_op(op, 0, "");
        return;
    }

    /* The Trust phase means Pair itself already succeeded. Remember the device
     * even if the final Connect call fails; the retry loop can connect it later. */
    if (!msg[0] && op->kind == BT_ACTION_PAIR &&
        op->pair_phase == BT_PAIR_PHASE_TRUST)
        bt_auto_add(op->a, op->adapter_address, op->mac);

    if (!msg[0] && op->kind == BT_ACTION_PAIR && op->from_found &&
        bt_pair_next_phase(op->a, op))
        return;

    /* BlueZ owns the connection lifecycle. The footer only reports what the
     * method call returned; rows follow the later PropertiesChanged signals. */
    bt_finish_op(op, !msg[0], msg[0] ? msg : NULL);
}

static void bt_cancel_op(App *a)
{
    bt_op_detach(a);
    if (a->bt_cancel)
        g_cancellable_cancel(a->bt_cancel);
    a->ui.bt_action_kind = BT_ACTION_NONE;
    a->ui.bt_action_row = -1;
}

static void set_bt_radio(App *a, int on)
{
    Ui *u = &a->ui;
    if (!a->bt_bus || !u->bt_adapter_path[0] || !u->allow_mutation) {
        u->bt_msg_ok = 0;
        snprintf(u->bt_msg, sizeof u->bt_msg, "Failed: Bluetooth unavailable.");
        u->bt_msg_t = u->t;
        mark_dirty(a);
        return;
    }
    if (a->bt_op && a->bt_op->kind != BT_OP_POWER)
        return;             /* let the current device action finish */

    if (!on)
        stop_bt_discovery(a);

    bt_op_detach(a);
    BtOp *op = g_new0(BtOp, 1);
    op->a = a;
    op->kind = BT_OP_POWER;
    op->on = on;
    a->bt_op = op;
    a->bt_pending++;
    u->bt_power_pending = 1;
    u->bt_on = on;          /* optimistic, like the Wi-Fi toggle */
    bt_set_property(a->bt_bus, a->bt_cancel, u->bt_adapter_path,
                    BLUEZ_ADAPTER_IFACE, "Powered",
                    g_variant_new_boolean(on), bt_power_cb, op);
    mark_dirty(a);
}

/* Clicking the DISCOVERABLE value changes the Adapter1 property directly.
 * This is independent of the powered/device-action op queue. */
typedef struct {
    BtAsyncOp base;
    int on;
} BtDiscoverableOp;

static void bt_discoverable_cb(GObject *source, GAsyncResult *result,
                               gpointer data)
{
    BtDiscoverableOp *op = data;
    GError *err = NULL;
    GVariant *reply = source ? g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err) : NULL;
    if (reply)
        g_variant_unref(reply);

    /* Shutdown detaches every tracked op before cancelling the bus calls. */
    if (!op->base.a) {
        g_clear_error(&err);
        g_free(op);
        return;
    }

    App *a = op->base.a;
    bt_async_untrack(a, &op->base);

    if (op->base.gen != a->discoverable_gen) {
        g_clear_error(&err);
        g_free(op);
        return;
    }
    Ui *u = &a->ui;
    u->bt_discoverable_pending = 0;
    if (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_clear_error(&err);
        g_free(op);
        return;
    }

    char msg[256] = { 0 };
    if (err) {
        snprintf(msg, sizeof msg, "%s", err->message);
        g_clear_error(&err);
    }

    if (msg[0]) {
        u->bt_discoverable = !op->on;
        u->bt_msg_ok = 0;
        snprintf(u->bt_msg, sizeof u->bt_msg, "Failed: %.145s", msg);
        u->bt_msg_t = u->t;
    } else {
        u->bt_discoverable = op->on;
        u->bt_msg_ok = 1;
        snprintf(u->bt_msg, sizeof u->bt_msg, "%s",
                 op->on ? "Discoverable on" : "Discoverable off");
        u->bt_msg_t = u->t;
    }

    a->resync_at = mono_sec() + (msg[0] ? 1.0 : 0.3);
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
    g_free(op);
}

static void set_bt_discoverable(App *a, int on)
{
    Ui *u = &a->ui;
    if (!a->bt_bus || !u->bt_adapter_path[0] || !u->bt_on ||
        !u->allow_mutation) {
        u->bt_msg_ok = 0;
        snprintf(u->bt_msg, sizeof u->bt_msg,
                 "Failed: Bluetooth unavailable.");
        u->bt_msg_t = u->t;
        mark_dirty(a);
        return;
    }

    BtDiscoverableOp *op = g_new0(BtDiscoverableOp, 1);
    op->base.a = a;
    op->base.gen = ++a->discoverable_gen;
    op->on = on;
    bt_async_track(a, &op->base);
    u->bt_discoverable_pending = 1;
    u->bt_discoverable = on;          /* optimistic, like the radio toggle */

    /* Keep it discoverable until clicked again instead of expiring with
     * BlueZ's default DiscoverableTimeout. */
    if (on)
        bt_set_property(a->bt_bus, a->bt_cancel, u->bt_adapter_path,
                        BLUEZ_ADAPTER_IFACE, "DiscoverableTimeout",
                        g_variant_new_uint16(0), bt_ignore_cb, NULL);
    bt_set_property(a->bt_bus, a->bt_cancel, u->bt_adapter_path,
                    BLUEZ_ADAPTER_IFACE, "Discoverable",
                    g_variant_new_boolean(on), bt_discoverable_cb, op);
    mark_dirty(a);
}

/* ---- device discovery --------------------------------------------- */

typedef struct {
    BtAsyncOp base;
    int start;
} BtDiscoveryOp;

static void bt_discovery_cb(GObject *source, GAsyncResult *result, gpointer data)
{
    BtDiscoveryOp *op = data;
    GError *err = NULL;
    GVariant *reply = source ? g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err) : NULL;
    if (reply)
        g_variant_unref(reply);

    /* Shutdown detaches every tracked op before cancelling the bus calls. */
    if (!op->base.a) {
        g_clear_error(&err);
        g_free(op);
        return;
    }

    App *a = op->base.a;
    bt_async_untrack(a, &op->base);

    /* Ignore replies from a scan the user has already superseded; without a
     * generation token an old Start/Stop reply can roll back a newer one. */
    if (op->base.gen != a->discovery_gen) {
        g_clear_error(&err);
        g_free(op);
        return;
    }
    Ui *u = &a->ui;
    if (op->start)
        u->bt_discovery_pending = 0;
    else
        u->bt_discovery_stopping = 0;
    if (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_clear_error(&err);
        g_free(op);
        return;
    }
    char msg[256] = { 0 };
    if (err)
        snprintf(msg, sizeof msg, "%s", err->message);
    g_clear_error(&err);

    if (msg[0]) {
        u->bt_msg_ok = 0;
        snprintf(u->bt_msg, sizeof u->bt_msg, "Failed: %.145s", msg);
        u->bt_msg_t = u->t;
        if (op->start) {
            /* Roll back the optimistic discovery state. */
            u->bt_discovering = 0;
            u->bt_found_count = 0;
            a->bt_poll_at = 0.0;
        } else {
            /* StopDiscovery can fail with NotActive when BlueZ already stopped
             * on its own. Let the Discovering property decide instead of
             * forcing a false "Scanning" state until the next poll. */
            a->bt_refresh_at = mono_sec();
            a->bt_poll_at = mono_sec() + 2.0;
        }
        mark_dirty(a);
    } else if (op->start) {
        u->bt_msg_ok = 1;
        snprintf(u->bt_msg, sizeof u->bt_msg, "Searching for devices…");
        u->bt_msg_t = u->t;
        mark_dirty(a);
    }
    g_free(op);
}

static void start_bt_discovery(App *a)
{
    Ui *u = &a->ui;
    if (u->bt_discovering || !u->bt_on || !u->allow_mutation ||
        !a->bt_bus || !u->bt_adapter_path[0])
        return;

    BtDiscoveryOp *op = g_new0(BtDiscoveryOp, 1);
    op->base.a = a;
    op->base.gen = ++a->discovery_gen;
    op->start = 1;
    bt_async_track(a, &op->base);

    u->bt_discovering = 1;
    u->bt_discovery_pending = 1;
    u->bt_discovery_stopping = 0;
    u->bt_found_hold = 0;
    u->bt_found_hold_until = 0.0;
    u->bt_found_count = 0;
    a->bt_poll_at = mono_sec() + 2.0;

    /* BlueZ refuses Device1.Pair while the adapter is not pairable, and a
     * remote device cannot complete the handshake if we are not connectable. */
    bt_set_property(a->bt_bus, a->bt_cancel, u->bt_adapter_path,
                    BLUEZ_ADAPTER_IFACE, "Pairable",
                    g_variant_new_boolean(TRUE), bt_ignore_cb, NULL);
    bt_set_property(a->bt_bus, a->bt_cancel, u->bt_adapter_path,
                    BLUEZ_ADAPTER_IFACE, "Connectable",
                    g_variant_new_boolean(TRUE), bt_ignore_cb, NULL);

    g_dbus_connection_call(a->bt_bus, BLUEZ_SERVICE, u->bt_adapter_path,
                           BLUEZ_ADAPTER_IFACE, "StartDiscovery", NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE, BT_SET_TIMEOUT_MS,
                           a->bt_cancel, bt_discovery_cb, op);
    mark_dirty(a);
}

static void stop_bt_discovery(App *a)
{
    Ui *u = &a->ui;
    if (!u->bt_discovering)
        return;

    u->bt_discovering = 0;
    u->bt_discovery_pending = 0;
    u->bt_discovery_stopping = 1;
    if (!u->bt_found_hold)
        u->bt_found_count = 0;
    a->bt_poll_at = 0.0;

    if (a->bt_bus && u->bt_adapter_path[0] && u->allow_mutation) {
        BtDiscoveryOp *op = g_new0(BtDiscoveryOp, 1);
        op->base.a = a;
        op->base.gen = ++a->discovery_gen;
        op->start = 0;
        bt_async_track(a, &op->base);
        g_dbus_connection_call(a->bt_bus, BLUEZ_SERVICE, u->bt_adapter_path,
                               BLUEZ_ADAPTER_IFACE, "StopDiscovery", NULL, NULL,
                               G_DBUS_CALL_FLAGS_NONE, BT_SET_TIMEOUT_MS,
                               a->bt_cancel, bt_discovery_cb, op);
    } else {
        a->discovery_gen++;
        u->bt_discovery_stopping = 0;
    }
    mark_dirty(a);
}

/* shut-down path: cancel the generic cancellable only after StopDiscovery
 * has actually been delivered, otherwise the pending async call is dropped
 * and BlueZ keeps scanning after the panel exits. */
static void stop_bt_discovery_sync(App *a)
{
    Ui *u = &a->ui;
    if (!u->bt_discovering && !u->bt_discovery_stopping)
        return;

    /* Any outstanding async reply is now irrelevant: we are shutting down.
     * A StopDiscovery may already be in flight with bt_discovering cleared, so
     * deliver the synchronous stop for either state before cancelling the
     * shared cancellable in app_cleanup(). */
    a->discovery_gen++;
    u->bt_discovery_pending = 0;
    u->bt_discovery_stopping = 0;

    if (a->bt_bus && u->bt_adapter_path[0] && u->allow_mutation) {
        GError *err = NULL;
        GVariant *reply = g_dbus_connection_call_sync(
            a->bt_bus, BLUEZ_SERVICE, u->bt_adapter_path,
            BLUEZ_ADAPTER_IFACE, "StopDiscovery", NULL, NULL,
            G_DBUS_CALL_FLAGS_NONE, BT_STOP_TIMEOUT_MS, NULL, &err);
        if (reply)
            g_variant_unref(reply);
        g_clear_error(&err);
    }
    u->bt_discovering = 0;
    u->bt_discovery_pending = 0;
    u->bt_found_count = 0;
    a->bt_poll_at = 0.0;
}

static void toggle_bt_discovery(App *a)
{
    if (a->ui.bt_discovering)
        stop_bt_discovery(a);
    else
        start_bt_discovery(a);
}

/* ---- adapter picker ------------------------------------------------ */

static void bt_picker_close(App *a)
{
    Ui *u = &a->ui;
    if (!u->bt_picker_open && u->bt_picker_item < 0 &&
        u->bt_picker_key_item < 0)
        return;
    u->bt_picker_open = 0;
    u->bt_picker_from_card = 0;
    u->bt_picker_item = -1;
    u->bt_picker_key_item = -1;
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void bt_picker_show(App *a, int from_card)
{
    Ui *u = &a->ui;
    if (u->tab != TAB_BLUETOOTH || u->adapter_count <= 0 ||
        u->connect_open || u->pair_open || a->bt_op)
        return;
    u->bt_picker_open = 1;
    u->bt_picker_from_card = from_card ? 1 : 0;
    u->bt_picker_key_item = u->adapter_sel;
    u->bt_picker_item = u->adapter_sel;
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

/* Changing adapters is a view switch, not a device action. Stop scanning on
 * the old adapter before its path changes, then refresh so the device rows
 * only contain devices owned by the newly selected adapter. */
static void select_bt_adapter(App *a, int idx)
{
    Ui *u = &a->ui;
    if (idx < 0 || idx >= u->adapter_count || a->bt_op) {
        bt_picker_close(a);
        return;
    }
    if (idx == u->adapter_sel) {
        bt_picker_close(a);
        return;
    }

    if (u->bt_discovering || u->bt_discovery_pending ||
        u->bt_discovery_stopping)
        stop_bt_discovery(a);
    a->discovery_gen++;
    a->discoverable_gen++;
    u->bt_discovery_pending = 0;
    u->bt_discovery_stopping = 0;
    u->bt_power_pending = 0;
    u->bt_discoverable_pending = 0;

    u->bt_found_hold = 0;
    u->bt_found_hold_until = 0.0;
    u->bt_found_count = 0;
    u->list_scroll = 0.0;
    u->list_scroll_target = 0.0;
    u->bt_action_kind = BT_ACTION_NONE;
    u->bt_action_row = -1;
    u->bt_msg[0] = 0;

    u->adapter_sel = idx;
    snprintf(u->adapter_sel_path, sizeof u->adapter_sel_path, "%s",
             u->adapters[idx].path);
    read_bt(u, a->bt_bus, a->bt_cancel);
    bt_picker_close(a);
}

static void bt_picker_key(App *a, uint32_t key)
{
    Ui *u = &a->ui;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(a->xkb_state, key + 8);

    if (sym == XKB_KEY_Escape || sym == XKB_KEY_q || sym == XKB_KEY_Q) {
        bt_picker_close(a);
        return;
    }
    if (u->adapter_count <= 0)
        return;

    int item = u->bt_picker_key_item >= 0 ? u->bt_picker_key_item :
                                            u->adapter_sel;
    if (sym == XKB_KEY_Up || sym == XKB_KEY_k || sym == XKB_KEY_K) {
        item--;
        if (item < 0)
            item = u->adapter_count - 1;
    } else if (sym == XKB_KEY_Down || sym == XKB_KEY_j ||
               sym == XKB_KEY_J) {
        item++;
        if (item >= u->adapter_count)
            item = 0;
    } else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        select_bt_adapter(a, item);
        return;
    } else {
        return;
    }
    u->bt_picker_key_item = item;
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

/* Send the one-shot D-Bus method for a user action. BlueZ drives the rest. */
static void bt_launch_op(App *a, BtOp *op)
{
    if (!bt_op_live(op)) {
        g_free(op);
        return;
    }
    if (op->kind == BT_ACTION_TRUST) {
        /* Blueman's Trust action is just a Device1 property write. It is
         * idempotent, so re-clicking TRUST on an already trusted device is
         * harmless. */
        bt_set_property(a->bt_bus, a->bt_cancel, op->path,
                        BLUEZ_DEVICE_IFACE, "Trusted",
                        g_variant_new_boolean(TRUE), bt_action_cb, op);
        return;
    }
    if (op->kind == BT_ACTION_FORGET) {
        /* RemoveDevice is an Adapter1 method on the adapter object, not an
         * ObjectManager method on the root object. */
        g_dbus_connection_call(a->bt_bus, BLUEZ_SERVICE, op->adapter_path,
                               BLUEZ_ADAPTER_IFACE, "RemoveDevice",
                               g_variant_new("(o)", op->path), NULL,
                               G_DBUS_CALL_FLAGS_NONE, BT_ACTION_TIMEOUT_MS,
                               a->bt_cancel, bt_action_cb, op);
        return;
    }

    const char *method = "Connect";
    int timeout = BT_CONNECT_TIMEOUT_MS;
    if (op->kind == BT_ACTION_DISCONNECT) {
        method = "Disconnect";
        timeout = BT_ACTION_TIMEOUT_MS;
    } else if (op->kind == BT_ACTION_PAIR) {
        method = "Pair";
        /* Pairing waits on the agent dialog, so allow plenty of time. */
        timeout = BT_PAIR_TIMEOUT_MS;
    }
    g_dbus_connection_call(a->bt_bus, BLUEZ_SERVICE, op->path,
                           BLUEZ_DEVICE_IFACE, method, NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE, timeout,
                           a->bt_cancel, bt_action_cb, op);
}

static void start_bt_action(App *a, int kind, int row)
{
    Ui *u = &a->ui;
    int total = u->bt_count + u->bt_found_count;
    if (!u->bt_on || !u->allow_mutation || u->connect_open ||
        u->connect_busy || u->pair_open ||
        u->wifi_action_kind != WIFI_ACTION_NONE ||
        a->bt_op || row < 0 || row >= total)
        return;

    int found = row >= u->bt_count;
    BtDev *d = found ? &u->bt_found[row - u->bt_count] : &u->bt[row];
    if (!a->bt_bus || !d->path[0]) {
        u->bt_msg_ok = 0;
        snprintf(u->bt_msg, sizeof u->bt_msg, "Failed: Bluetooth unavailable.");
        u->bt_msg_t = u->t;
        update_hover(a);
        update_cursor(a);
        mark_dirty(a);
        return;
    }

    BtOp *op = g_new0(BtOp, 1);
    op->a = a;
    op->kind = kind;
    snprintf(op->name, sizeof op->name, "%s", d->name);
    snprintf(op->mac, sizeof op->mac, "%s", d->mac);
    snprintf(op->path, sizeof op->path, "%s", d->path);
    /* Forget is an Adapter1.RemoveDevice call, so carry the device's own
     * parent adapter instead of assuming the currently selected one. */
    snprintf(op->adapter_path, sizeof op->adapter_path, "%s",
             d->adapter_path[0] ? d->adapter_path : u->bt_adapter_path);
    snprintf(op->adapter_address, sizeof op->adapter_address, "%s",
             d->adapter_address[0] ? d->adapter_address :
             (u->adapter_sel >= 0 ? u->adapters[u->adapter_sel].address : ""));
    op->from_found = found ? 1 : 0;
    op->pair_phase = BT_PAIR_PHASE_PAIR;
    a->bt_op = op;
    a->bt_pending++;
    u->bt_action_kind = kind;
    u->bt_action_row = row;
    u->bt_msg[0] = 0;
    mark_dirty(a);

    if (found) {
        /* BlueZ can replace an advertising object with a connected/paired one
         * mid-action. Hold the row until the call finishes; it is dropped as
         * soon as a real row for the same MAC appears. */
        u->bt_found_hold = 1;
    }
    /* Keep our agent default right before Pair/Connect. Another Bluetooth UI
     * can take the default role, which also resets the adapter IO capability
     * and makes BlueZ choose a no-prompt path. Both calls go over the same
     * D-Bus connection, so BlueZ processes RequestDefaultAgent first. */
    if (kind == BT_ACTION_PAIR || kind == BT_ACTION_CONNECT)
        bt_agent_request_default(a);

    /* Pair and Connect both go straight to the Device1 object BlueZ already
     * published. Blueman does the same and never stops discovery for an
     * action, so the object stays valid while the request is in flight. */
    bt_launch_op(a, op);
}

/* ------------------------------------------------------------------ */
/*  BlueZ pairing agent and its dialog                                 */
/* ------------------------------------------------------------------ */

static const char *find_bt_name(Ui *u, const char *path)
{
    if (!path)
        return NULL;
    for (int i = 0; i < u->bt_count; i++)
        if (!strcmp(u->bt[i].path, path))
            return u->bt[i].name;
    for (int i = 0; i < u->bt_found_count; i++)
        if (!strcmp(u->bt_found[i].path, path))
            return u->bt_found[i].name;
    return NULL;
}

static const char *pair_prompt(PairModalKind kind)
{
    switch (kind) {
    case PAIR_MODAL_PIN:             return "Enter the PIN shown on the device.";
    case PAIR_MODAL_PASSKEY:         return "Enter the passkey shown on the device.";
    case PAIR_MODAL_CONFIRM:         return "Confirm this code matches the device.";
    case PAIR_MODAL_DISPLAY_PIN:     return "Type this PIN on the device, then press Enter there.";
    case PAIR_MODAL_DISPLAY_PASSKEY: return "Type this passkey on the device, then press Enter there.";
    case PAIR_MODAL_AUTHORIZE:       return "Allow this device to pair?";
    case PAIR_MODAL_SERVICE:         return "Trust this device and allow service?";
    default:                         return "";
    }
}

static const char *pair_button_label(PairModalKind kind)
{
    if (kind == PAIR_MODAL_PIN || kind == PAIR_MODAL_PASSKEY ||
        kind == PAIR_MODAL_CONFIRM)
        return "PAIR";
    if (kind == PAIR_MODAL_DISPLAY_PIN || kind == PAIR_MODAL_DISPLAY_PASSKEY)
        return "DONE";
    if (kind == PAIR_MODAL_AUTHORIZE)
        return "ALLOW";
    if (kind == PAIR_MODAL_SERVICE)
        return "ALWAYS";
    return "CONFIRM";
}

static int pair_wants_entry(PairModalKind kind)
{
    return kind == PAIR_MODAL_PIN || kind == PAIR_MODAL_PASSKEY;
}

static void pair_modal_clear(Ui *u)
{
    u->pair_open = 0;
    u->pair_kind = PAIR_MODAL_NONE;
    u->pair_device[0] = 0;
    u->pair_code[0] = 0;
    u->pair_entry[0] = 0;
    u->pair_msg[0] = 0;
    u->hover_pair_field = 0;
    u->hover_pair_cancel = 0;
    u->hover_pair_confirm = 0;
}

/* DisplayPinCode/DisplayPasskey have no held D-Bus reply, so this only removes
 * the informational popup. Blueman does the same when the device pairs or
 * disconnects; it must never answer Canceled for these methods. */
static void bt_agent_close_display(App *a)
{
    Ui *u = &a->ui;
    if (!a->bt_agent_display_only || !u->pair_open)
        return;
    a->bt_agent_display_only = 0;
    a->bt_agent_display_path[0] = 0;
    pair_modal_clear(u);
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void pair_modal_open(App *a, PairModalKind kind,
                            const char *path, const char *code)
{
    Ui *u = &a->ui;
    /* A pairing request can arrive while a Wi-Fi password dialog is open, or
     * while our own Device1.Connect is still in flight. The compact popup is
     * higher priority and is painted on top; closing it restores the dialog
     * underneath. */
    if (u->pair_open)
        return;
    bt_picker_close(a);
    const char *name = find_bt_name(u, path);
    u->pair_open = 1;
    u->pair_kind = kind;
    snprintf(u->pair_device, sizeof u->pair_device, "%s",
             (name && name[0]) ? name : "Bluetooth device");
    snprintf(u->pair_code, sizeof u->pair_code, "%s", code ? code : "");
    u->pair_entry[0] = 0;
    u->pair_msg[0] = 0;
    u->pair_caret_t = u->t;
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void paint_pair_modal(cairo_t *cr, Ui *u)
{
    if (!u->pair_open)
        return;

    /* A small card, not a full-screen modal: BlueZ may ask while Connect is
     * still running, and any Wi-Fi dialog underneath must stay visible. */
    double x = PAIR_POPUP_X;
    double y = PAIR_POPUP_Y;
    double w = PAIR_POPUP_W;
    double h = PAIR_POPUP_H;
    double pad = PAIR_POPUP_PAD;

    rounded_rect(cr, x + 3.0, y + 6.0, w, h, 13.0);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.48);
    cairo_fill(cr);

    rounded_rect(cr, x, y, w, h, 13.0);
    rgba(cr, C_CARD_HI, 0.985);
    cairo_fill_preserve(cr);
    rounded_rect(cr, x, y, w, h, 13.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.78);
    cairo_stroke(cr);

    line(cr, x + pad, y + 0.5, x + w - pad, y + 0.5,
         1.2, C_ACCENT, 0.62);

    text_draw(cr, "PAIRING REQUEST", 7.5, 600, C_ACCENT, 0.92,
              x + pad, y + 17.0, ALIGN_LEFT, 1.4);

    cairo_save(cr);
    cairo_rectangle(cr, x + pad, y + 26.0, w - pad * 2.0, 22.0);
    cairo_clip(cr);
    text_draw(cr, u->pair_device, 13.0, 600, C_FG, 0.97,
              x + pad, y + 39.0, ALIGN_LEFT, 0.0);
    cairo_restore(cr);

    text_draw(cr, pair_prompt(u->pair_kind), 8.1, 400, C_DIM, 0.76,
              x + pad, y + 61.0, ALIGN_LEFT, 0.12);

    if (pair_wants_entry(u->pair_kind)) {
        double fx = x + pad;
        double fy = PAIR_POPUP_FIELD_Y;
        double fw = w - pad * 2.0;
        double fh = PAIR_POPUP_FIELD_H;

        rounded_rect(cr, fx, fy, fw, fh, 8.0);
        rgba(cr, C_TRACK, 0.94);
        cairo_fill_preserve(cr);
        rounded_rect(cr, fx, fy, fw, fh, 8.0);
        cairo_set_line_width(cr, 1.0);
        rgba(cr, C_ACCENT, u->hover_pair_field ? 0.72 : 0.52);
        cairo_stroke(cr);

        cairo_save(cr);
        cairo_rectangle(cr, fx + 2.0, fy + 2.0, fw - 4.0, fh - 4.0);
        cairo_clip(cr);
        if (u->pair_entry[0]) {
            char masked[128];
            connect_password_mask(u->pair_entry, masked, sizeof masked);
            text_draw(cr, masked, 10.2, 500, C_FG, 0.9,
                      fx + 12.0, fy + 10.0, ALIGN_LEFT, 0.3);
        } else {
            text_draw(cr, u->pair_kind == PAIR_MODAL_PASSKEY ?
                      "Passkey" : "PIN", 9.3, 400, C_FAINT, 0.6,
                      fx + 14.0, fy + 10.0, ALIGN_LEFT, 0.1);
        }
        cairo_restore(cr);
    } else if (u->pair_kind == PAIR_MODAL_CONFIRM ||
               u->pair_kind == PAIR_MODAL_DISPLAY_PIN ||
               u->pair_kind == PAIR_MODAL_DISPLAY_PASSKEY) {
        text_draw(cr, u->pair_code[0] ? u->pair_code : "—",
                  15.0, 600, C_ACCENT, 0.96,
                  x + w / 2.0, y + 84.0, ALIGN_CENTER, 1.9);
    } else if (u->pair_code[0]) {
        char svc[160];
        snprintf(svc, sizeof svc, "Service: %s", u->pair_code);
        cairo_save(cr);
        cairo_rectangle(cr, x + pad, y + 78.0, w - pad * 2.0, 18.0);
        cairo_clip(cr);
        text_draw(cr, svc, 7.8, 400, C_DIM, 0.68,
                  x + pad, y + 83.0, ALIGN_LEFT, 0.1);
        cairo_restore(cr);
    }

    if (u->pair_msg[0])
        text_draw(cr, u->pair_msg, 7.6, 500, C_RED, 0.84,
                  x + pad, y + 111.0, ALIGN_LEFT, 0.1);

    double by = PAIR_POPUP_BTN_Y;
    double bh = PAIR_POPUP_BTN_H;
    double bw = PAIR_POPUP_BTN_W;
    double bx1 = x + pad;
    double bx2 = x + w - pad - bw;

    rounded_rect(cr, bx1, by, bw, bh, 8.0);
    rgba(cr, u->hover_pair_cancel ? C_CARD_HI : C_CARD, 0.96);
    cairo_fill_preserve(cr);
    rounded_rect(cr, bx1, by, bw, bh, 8.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_BORDER, 0.58);
    cairo_stroke(cr);
    text_draw(cr, "CANCEL", 8.0, 600, C_DIM, 0.88,
              bx1 + bw / 2.0, by + 10.0, ALIGN_CENTER, 1.2);

    rounded_rect(cr, bx2, by, bw, bh, 8.0);
    rgba(cr, u->hover_pair_confirm ? C_ACCENT_HI : C_ACCENT, 0.95);
    cairo_fill_preserve(cr);
    rounded_rect(cr, bx2, by, bw, bh, 8.0);
    cairo_set_line_width(cr, 1.0);
    rgba(cr, C_ACCENT, 0.75);
    cairo_stroke(cr);
    text_draw(cr, pair_button_label(u->pair_kind), 8.0, 600, C_ON_ACCENT, 0.97,
              bx2 + bw / 2.0, by + 10.0, ALIGN_CENTER, 1.2);

    text_draw(cr, "ENTER confirm · ESC cancel", 7.0, 500,
              C_FAINT, 0.5, x + w / 2.0, y + h - 9.0,
              ALIGN_CENTER, 0.25);
}

static void paint_pair_caret(cairo_t *cr, Ui *u)
{
    if (!u->pair_open || !pair_wants_entry(u->pair_kind))
        return;

    double phase = fmod(u->t - u->pair_caret_t, 1.06);
    if (phase < 0.0)
        phase += 1.06;
    if (phase >= 0.53)
        return;

    double fx = PAIR_POPUP_X + PAIR_POPUP_PAD;
    double fy = PAIR_POPUP_FIELD_Y;
    double fw = PAIR_POPUP_W - PAIR_POPUP_PAD * 2.0;
    double fh = PAIR_POPUP_FIELD_H;
    double text_x = fx + 12.0;

    double width = 0.0;
    if (u->pair_entry[0]) {
        char masked[128];
        connect_password_mask(u->pair_entry, masked, sizeof masked);
        width = text_width(cr, masked, 10.2, 500, 0.3);
    }

    double cx = text_x + (width > 0.0 ? width + 2.0 : 0.0);
    double max_x = fx + fw - 10.0;
    if (cx > max_x) cx = max_x;
    if (cx < text_x) cx = text_x;

    cairo_save(cr);
    cairo_rectangle(cr, fx + 2.0, fy + 2.0, fw - 4.0, fh - 4.0);
    cairo_clip(cr);
    line(cr, cx, fy + 8.0, cx, fy + 24.0, 1.4, C_ACCENT_HI, 0.95);
    cairo_restore(cr);
}

/* ---- pairing agent replies ---------------------------------------- */

struct BtAgentTrustOp {
    BtAsyncOp base;
    GDBusMethodInvocation *invocation;
    char path[128];
};

/* A service authorization may be abandoned by BlueZ Cancel/Release or by
 * shutdown while the Trusted write is still in flight. Never answer the
 * stored invocation twice. */
static void bt_agent_trust_abandon(App *a)
{
    BtAgentTrustOp *op = a->bt_agent_trust_op;
    if (!op)
        return;
    op->invocation = NULL;
    bt_async_untrack(a, &op->base);
    op->base.a = NULL;       /* callback frees the orphan */
    a->bt_agent_trust_op = NULL;
}

static void bt_agent_trust_cb(GObject *source, GAsyncResult *result,
                              gpointer data)
{
    BtAgentTrustOp *op = data;
    GError *err = NULL;
    GVariant *reply = source ? g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err) : NULL;
    if (reply)
        g_variant_unref(reply);

    if (!op->base.a) {
        g_clear_error(&err);
        g_free(op);
        return;
    }

    App *a = op->base.a;
    bt_async_untrack(a, &op->base);
    if (a->bt_agent_trust_op == op)
        a->bt_agent_trust_op = NULL;

    GDBusMethodInvocation *inv = op->invocation;
    op->invocation = NULL;
    if (op->base.gen != a->bt_agent_gen || !inv) {
        /* Do not leave BlueZ waiting if the agent was replaced mid-write. */
        if (inv)
            g_dbus_method_invocation_return_dbus_error(
                inv, "org.bluez.Error.Canceled", "Pairing agent changed");
        g_clear_error(&err);
        g_free(op);
        return;
    }
    if (err) {
        fprintf(stderr, "jtnetworks: cannot trust %s for service: %s\n",
                op->path, err->message);
        g_dbus_method_invocation_return_dbus_error(
            inv, "org.bluez.Error.Rejected", "Could not mark device trusted");
        g_clear_error(&err);
    } else {
        g_dbus_method_invocation_return_value(inv, NULL);
    }
    g_free(op);
}

static void bt_agent_cancel(App *a)
{
    Ui *u = &a->ui;
    a->bt_agent_display_only = 0;
    a->bt_agent_display_path[0] = 0;
    bt_agent_trust_abandon(a);

    /* Match Blueman's replies: typed PIN/passkey and service authorization
     * denials are Rejected; confirmation/authorization denials are Canceled. */
    const char *error = "org.bluez.Error.Canceled";
    const char *message = "Pairing canceled";
    if (u->pair_open &&
        (u->pair_kind == PAIR_MODAL_PIN || u->pair_kind == PAIR_MODAL_PASSKEY ||
         u->pair_kind == PAIR_MODAL_SERVICE)) {
        error = "org.bluez.Error.Rejected";
        message = "Pairing rejected";
    }
    if (a->bt_agent_invocation) {
        g_dbus_method_invocation_return_dbus_error(
            a->bt_agent_invocation, error, message);
        a->bt_agent_invocation = NULL;
    }
    a->bt_agent_path[0] = 0;
    if (u->pair_open) {
        pair_modal_clear(u);
        update_hover(a);
        update_cursor(a);
        mark_dirty(a);
    }
}

static void bt_agent_submit(App *a)
{
    Ui *u = &a->ui;
    if (!u->pair_open)
        return;

    /* DisplayPinCode/DisplayPasskey are notifications: BlueZ already got its
     * void reply when the dialog opened. Dismissing the dialog must not send
     * a second reply or hold up a later RequestConfirmation. */
    if (a->bt_agent_display_only) {
        bt_agent_close_display(a);
        return;
    }

    GDBusMethodInvocation *inv = a->bt_agent_invocation;
    if (!inv)
        return;
    PairModalKind kind = u->pair_kind;

    if (pair_wants_entry(kind) && !u->pair_entry[0]) {
        snprintf(u->pair_msg, sizeof u->pair_msg, "Enter a code first.");
        mark_dirty(a);
        return;
    }

    /* Blueman's "Always accept" action marks the device Trusted before it
     * answers AuthorizeService. Hold the reply until the property write has
     * completed; replying first lets BlueZ authorize a service before Trusted
     * is actually applied (or silently ignore a failed write). */
    BtAgentTrustOp *trust_op = NULL;
    if (kind == PAIR_MODAL_SERVICE && a->bt_bus && a->bt_agent_path[0]) {
        trust_op = g_new0(BtAgentTrustOp, 1);
        trust_op->base.a = a;
        trust_op->base.gen = a->bt_agent_gen;
        trust_op->invocation = inv;
        snprintf(trust_op->path, sizeof trust_op->path, "%s",
                 a->bt_agent_path);
        a->bt_agent_trust_op = trust_op;
        bt_async_track(a, &trust_op->base);
    }

    if (kind == PAIR_MODAL_PIN) {
        g_dbus_method_invocation_return_value(
            inv, g_variant_new("(s)", u->pair_entry));
    } else if (kind == PAIR_MODAL_PASSKEY) {
        guint32 passkey = (guint32)g_ascii_strtoull(u->pair_entry, NULL, 10);
        g_dbus_method_invocation_return_value(
            inv, g_variant_new("(u)", passkey));
    } else if (!trust_op) {
        g_dbus_method_invocation_return_value(inv, NULL);
    }

    a->bt_agent_invocation = NULL;
    a->bt_agent_path[0] = 0;
    pair_modal_clear(u);
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);

    if (trust_op)
        bt_set_property(a->bt_bus, a->bt_cancel, trust_op->path,
                        BLUEZ_DEVICE_IFACE, "Trusted",
                        g_variant_new_boolean(TRUE), bt_agent_trust_cb,
                        trust_op);
}

/* ---- pairing dialog hit tests ------------------------------------- */

static int hit_pair_field(App *a, double x, double y)
{
    return a->ui.pair_open && pair_wants_entry(a->ui.pair_kind) &&
           x >= PAIR_POPUP_X + PAIR_POPUP_PAD &&
           x <= PAIR_POPUP_X + PAIR_POPUP_W - PAIR_POPUP_PAD &&
           y >= PAIR_POPUP_FIELD_Y &&
           y <= PAIR_POPUP_FIELD_Y + PAIR_POPUP_FIELD_H;
}

static int hit_pair_cancel(App *a, double x, double y)
{
    return a->ui.pair_open &&
           x >= PAIR_POPUP_X + PAIR_POPUP_PAD &&
           x <= PAIR_POPUP_X + PAIR_POPUP_PAD + PAIR_POPUP_BTN_W &&
           y >= PAIR_POPUP_BTN_Y &&
           y <= PAIR_POPUP_BTN_Y + PAIR_POPUP_BTN_H;
}

static int hit_pair_confirm(App *a, double x, double y)
{
    double bx = PAIR_POPUP_X + PAIR_POPUP_W - PAIR_POPUP_PAD -
                PAIR_POPUP_BTN_W;
    return a->ui.pair_open &&
           x >= bx && x <= bx + PAIR_POPUP_BTN_W &&
           y >= PAIR_POPUP_BTN_Y &&
           y <= PAIR_POPUP_BTN_Y + PAIR_POPUP_BTN_H;
}

static size_t utf8_seq_len(unsigned char c)
{
    if (c < 0x80)
        return 1;
    if ((c & 0xE0) == 0xC0)
        return 2;
    if ((c & 0xF0) == 0xE0)
        return 3;
    if ((c & 0xF8) == 0xF0)
        return 4;
    return 0;
}

static void pair_modal_key(App *a, uint32_t key)
{
    Ui *u = &a->ui;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(a->xkb_state, key + 8);

    if (sym == XKB_KEY_Escape) {
        bt_agent_cancel(a);
        return;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        bt_agent_submit(a);
        return;
    }
    if (!pair_wants_entry(u->pair_kind))
        return;

    if (sym == XKB_KEY_BackSpace) {
        size_t len = strlen(u->pair_entry);
        if (len > 0) {
            size_t n = len - 1;
            while (n > 0 && ((unsigned char)u->pair_entry[n] & 0xC0) == 0x80)
                n--;
            u->pair_entry[n] = 0;
            u->pair_msg[0] = 0;
            u->pair_caret_t = u->t;
            mark_dirty(a);
        }
        return;
    }

    char buf[16];
    int n = xkb_state_key_get_utf8(a->xkb_state, key + 8, buf, sizeof buf);
    if (n <= 0)
        return;

    size_t len = strlen(u->pair_entry);
    size_t room = sizeof u->pair_entry - len - 1;
    if (room == 0)
        return;

    size_t add = 0;
    for (int i = 0; i < n; ) {
        unsigned char c = (unsigned char)buf[i];
        size_t clen = utf8_seq_len(c);
        if (clen == 0 || (size_t)(n - i) < clen) {
            i++;
            continue;
        }
        if (clen == 1 && (c < 0x20 || c == 0x7f)) {
            i++;
            continue;
        }
        if (u->pair_kind == PAIR_MODAL_PASSKEY &&
            (clen != 1 || !g_ascii_isdigit(c))) {
            i += (int)clen;
            continue;
        }
        /* Never store a truncated multibyte sequence near the buffer end. */
        if (add + clen > room)
            break;
        memcpy(u->pair_entry + len + add, buf + i, clen);
        add += clen;
        i += (int)clen;
    }
    if (add > 0) {
        u->pair_entry[len + add] = 0;
        u->pair_msg[0] = 0;
        u->pair_caret_t = u->t;
        mark_dirty(a);
    }
}

/* ---- org.bluez.Agent1 --------------------------------------------- */

static const char bt_agent_xml[] =
    "<node>"
    "  <interface name='org.bluez.Agent1'>"
    "    <method name='Release'/>"
    "    <method name='RequestPinCode'>"
    "      <arg name='device' type='o' direction='in'/>"
    "      <arg name='pincode' type='s' direction='out'/>"
    "    </method>"
    "    <method name='DisplayPinCode'>"
    "      <arg name='device' type='o' direction='in'/>"
    "      <arg name='pincode' type='s' direction='in'/>"
    "    </method>"
    "    <method name='RequestPasskey'>"
    "      <arg name='device' type='o' direction='in'/>"
    "      <arg name='passkey' type='u' direction='out'/>"
    "    </method>"
    "    <method name='DisplayPasskey'>"
    "      <arg name='device' type='o' direction='in'/>"
    "      <arg name='passkey' type='u' direction='in'/>"
    "      <arg name='entered' type='q' direction='in'/>"
    "    </method>"
    "    <method name='RequestConfirmation'>"
    "      <arg name='device' type='o' direction='in'/>"
    "      <arg name='passkey' type='u' direction='in'/>"
    "    </method>"
    "    <method name='RequestAuthorization'>"
    "      <arg name='device' type='o' direction='in'/>"
    "    </method>"
    "    <method name='AuthorizeService'>"
    "      <arg name='device' type='o' direction='in'/>"
    "      <arg name='uuid' type='s' direction='in'/>"
    "    </method>"
    "    <method name='Cancel'/>"
    "  </interface>"
    "</node>";

static void bt_agent_method_call(GDBusConnection *connection,
                                 const gchar *sender, const gchar *object_path,
                                 const gchar *interface_name,
                                 const gchar *method_name, GVariant *params,
                                 GDBusMethodInvocation *invocation,
                                 gpointer user_data)
{
    (void)connection; (void)sender; (void)object_path; (void)interface_name;
    App *a = user_data;
    Ui *u = &a->ui;
    PairModalKind kind = PAIR_MODAL_NONE;
    gchar *path = NULL;
    const gchar *code = NULL;
    guint32 passkey = 0;
    guint16 entered = 0;
    int display_only = 0;
    char codebuf[32] = { 0 };

    if (!g_strcmp0(method_name, "Cancel")) {
        bt_agent_cancel(a);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (!g_strcmp0(method_name, "Release")) {
        /* BlueZ may release us while an agent prompt is still pending;
         * answer that invocation too or the pairing hangs until timeout. */
        bt_agent_cancel(a);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }

    if (!g_strcmp0(method_name, "DisplayPinCode")) {
        g_variant_get(params, "(o&s)", &path, &code);
        kind = PAIR_MODAL_DISPLAY_PIN;
        display_only = 1;
    } else if (!g_strcmp0(method_name, "DisplayPasskey")) {
        /* BlueZ declares entered as uint16, not uint32. A wrong signature here
         * makes GDBus reject every DisplayPasskey call and stalls pairing. */
        g_variant_get(params, "(ouq)", &path, &passkey, &entered);
        snprintf(codebuf, sizeof codebuf, "%06u", passkey);
        code = codebuf;
        kind = PAIR_MODAL_DISPLAY_PASSKEY;
        display_only = 1;
    } else {
        /* A display popup is informational only; make room for a real
         * RequestConfirmation/Passkey prompt if BlueZ sends one next. */
        if (a->bt_agent_display_only && u->pair_open) {
            a->bt_agent_display_only = 0;
            a->bt_agent_display_path[0] = 0;
            pair_modal_clear(u);
        }
        /* connect_open is the Wi-Fi password dialog, not a Bluetooth agent
         * request. Pairing popups sit above it, so it must not block a BlueZ
         * request raised while a device is connecting. */
        if (a->bt_agent_invocation || u->pair_open) {
            /* Blueman rejects a second agent request with Canceled. */
            g_dbus_method_invocation_return_dbus_error(
                invocation, "org.bluez.Error.Canceled",
                "Another pairing request is pending");
            return;
        }
        if (!g_strcmp0(method_name, "RequestPinCode")) {
            g_variant_get(params, "(o)", &path);
            kind = PAIR_MODAL_PIN;
        } else if (!g_strcmp0(method_name, "RequestPasskey")) {
            g_variant_get(params, "(o)", &path);
            kind = PAIR_MODAL_PASSKEY;
        } else if (!g_strcmp0(method_name, "RequestConfirmation")) {
            g_variant_get(params, "(ou)", &path, &passkey);
            snprintf(codebuf, sizeof codebuf, "%06u", passkey);
            code = codebuf;
            kind = PAIR_MODAL_CONFIRM;
        } else if (!g_strcmp0(method_name, "RequestAuthorization")) {
            g_variant_get(params, "(o)", &path);
            kind = PAIR_MODAL_AUTHORIZE;
        } else if (!g_strcmp0(method_name, "AuthorizeService")) {
            g_variant_get(params, "(o&s)", &path, &code);
            kind = PAIR_MODAL_SERVICE;
        } else {
            g_dbus_method_invocation_return_error(
                invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
                "Unknown agent method");
            return;
        }
    }
    (void)entered;

    if (display_only) {
        /* BlueZ expects these methods to return immediately. Never hold their
         * invocation: DisplayPasskey is repeated as keys are typed and can be
         * followed by a separate confirmation request. */
        if (!a->bt_agent_invocation) {
            if (!u->pair_open) {
                pair_modal_open(a, kind, path, code);
            } else {
                const char *name = find_bt_name(u, path);
                snprintf(u->pair_device, sizeof u->pair_device, "%s",
                         (name && name[0]) ? name : "Bluetooth device");
                u->pair_kind = kind;
                snprintf(u->pair_code, sizeof u->pair_code, "%s",
                         code ? code : "");
                mark_dirty(a);
            }
            snprintf(a->bt_agent_display_path,
                     sizeof a->bt_agent_display_path, "%s", path ? path : "");
            a->bt_agent_display_only = 1;
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
        g_free(path);
        return;
    }

    a->bt_agent_invocation = invocation;
    snprintf(a->bt_agent_path, sizeof a->bt_agent_path, "%s", path ? path : "");
    pair_modal_open(a, kind, path, code);
    g_free(path);
}

static const GDBusInterfaceVTable bt_agent_vtable = {
    .method_call = bt_agent_method_call,
};

typedef struct {
    BtAsyncOp base;
} BtAgentRegisterOp;

static void bt_agent_default_cb(GObject *source, GAsyncResult *result,
                                gpointer data);

/* A failed Agent1 registration means BlueZ will not call us for PIN/passkey
 * requests, so an outgoing Pair/Connect can fail with AuthenticationFailed and
 * no popup. Say so in the Bluetooth footer instead of only logging to stderr. */
static void bt_agent_footer_error(struct App *a)
{
    Ui *u = &a->ui;
    u->bt_msg_ok = 0;
    snprintf(u->bt_msg, sizeof u->bt_msg,
             "Pairing agent unavailable; Bluetooth prompts disabled.");
    u->bt_msg_t = u->t;
    mark_dirty(a);
}

/* Drop only the local Agent1 object. Used when AgentManager1.RegisterAgent
 * fails: leaving the object registered would make a later retry exit on the
 * bt_agent_id guard and never ask BlueZ to register again. */
static void bt_agent_drop_object(App *a)
{
    if (a->bt_agent_id && a->bt_bus)
        g_dbus_connection_unregister_object(a->bt_bus, a->bt_agent_id);
    a->bt_agent_id = 0;
    if (a->bt_agent_info) {
        g_dbus_node_info_unref(a->bt_agent_info);
        a->bt_agent_info = NULL;
    }
}

/* Keep our agent as BlueZ's default. Blueman requests default status after
 * registering; re-asserting it before Pair/Connect also covers another UI
 * taking the role (and changing the adapter IO capability) between actions. */
static void bt_agent_request_default(struct App *a)
{
    if (!a || !a->bt_bus || !a->bt_agent_id)
        return;

    BtAgentRegisterOp *op = g_new0(BtAgentRegisterOp, 1);
    op->base.a = a;
    op->base.gen = a->bt_agent_gen;
    bt_async_track(a, &op->base);
    g_dbus_connection_call(a->bt_bus, BLUEZ_SERVICE, BLUEZ_AGENT_MANAGER_PATH,
                           BLUEZ_AGENT_MANAGER_IFACE, "RequestDefaultAgent",
                           g_variant_new("(o)", BLUEZ_AGENT_PATH),
                           NULL, G_DBUS_CALL_FLAGS_NONE, BT_SET_TIMEOUT_MS,
                           a->bt_cancel, bt_agent_default_cb, op);
}

static void bt_agent_default_cb(GObject *source, GAsyncResult *result,
                                gpointer data)
{
    BtAgentRegisterOp *op = data;
    GError *err = NULL;
    GVariant *reply = source ? g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err) : NULL;
    if (reply)
        g_variant_unref(reply);

    /* Shutdown detaches every tracked op before cancelling the bus calls. */
    if (!op->base.a) {
        g_clear_error(&err);
        g_free(op);
        return;
    }

    App *a = op->base.a;
    bt_async_untrack(a, &op->base);

    if (op->base.gen != a->bt_agent_gen || !a->bt_agent_id) {
        g_clear_error(&err);
        g_free(op);
        return;
    }
    if (err) {
        /* Not fatal: outgoing Pair/Connect still use our own registered
         * agent, only unsolicited incoming requests need default status. */
        fprintf(stderr, "jtnetworks: cannot make pairing agent default: %s\n",
                err->message);
        g_clear_error(&err);
        g_free(op);
        return;
    }
    g_clear_error(&err);
    g_free(op);
}

/* BlueZ uses the agent registered by the D-Bus caller for actions started
 * here (Pair/Connect), but unsolicited pairing attempts from remote devices
 * go to the default agent. Register first, then request default status so
 * those incoming requests raise the same compact popup. A failed default
 * request only disables the incoming case; it must not break outgoing pairs. */
static void bt_agent_register_cb(GObject *source, GAsyncResult *result,
                                 gpointer data)
{
    BtAgentRegisterOp *op = data;
    GError *err = NULL;
    GVariant *reply = source ? g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err) : NULL;
    if (reply)
        g_variant_unref(reply);

    /* Shutdown detaches every tracked op before cancelling the bus calls. */
    if (!op->base.a) {
        g_clear_error(&err);
        g_free(op);
        return;
    }

    App *a = op->base.a;
    bt_async_untrack(a, &op->base);

    if (op->base.gen != a->bt_agent_gen || !a->bt_agent_id) {
        g_clear_error(&err);
        g_free(op);
        return;
    }
    if (err) {
        fprintf(stderr, "jtnetworks: cannot register pairing agent: %s\n",
                err->message);
        g_clear_error(&err);
        a->bt_agent_ok = 0;
        bt_agent_cancel(a);
        bt_agent_drop_object(a);
        bt_agent_footer_error(a);
        g_free(op);
        return;
    }
    g_clear_error(&err);
    a->bt_agent_ok = 1;
    g_free(op);
    bt_agent_request_default(a);
}

static void bt_agent_register(App *a)
{
    GError *err = NULL;

    if (!a->bt_bus || !a->ui.allow_mutation || a->bt_agent_id)
        return;

    a->bt_agent_info = g_dbus_node_info_new_for_xml(bt_agent_xml, &err);
    if (!a->bt_agent_info) {
        fprintf(stderr, "jtnetworks: agent introspection: %s\n",
                err ? err->message : "unknown error");
        g_clear_error(&err);
        bt_agent_footer_error(a);
        return;
    }

    a->bt_agent_id = g_dbus_connection_register_object(
        a->bt_bus, BLUEZ_AGENT_PATH, a->bt_agent_info->interfaces[0],
        &bt_agent_vtable, a, NULL, &err);
    if (!a->bt_agent_id) {
        fprintf(stderr, "jtnetworks: cannot register pairing agent: %s\n",
                err ? err->message : "unknown error");
        g_clear_error(&err);
        g_dbus_node_info_unref(a->bt_agent_info);
        a->bt_agent_info = NULL;
        bt_agent_footer_error(a);
        return;
    }

    BtAgentRegisterOp *op = g_new0(BtAgentRegisterOp, 1);
    op->base.a = a;
    op->base.gen = ++a->bt_agent_gen;
    bt_async_track(a, &op->base);
    g_dbus_connection_call(a->bt_bus, BLUEZ_SERVICE, BLUEZ_AGENT_MANAGER_PATH,
                           BLUEZ_AGENT_MANAGER_IFACE, "RegisterAgent",
                           g_variant_new("(os)", BLUEZ_AGENT_PATH,
                                         "KeyboardDisplay"),
                           NULL, G_DBUS_CALL_FLAGS_NONE, BT_SET_TIMEOUT_MS,
                           a->bt_cancel, bt_agent_register_cb, op);
}

static void bt_agent_unregister(App *a)
{
    a->bt_agent_gen++;
    a->bt_agent_ok = 0;
    bt_agent_cancel(a);
    if (a->bt_agent_id && a->bt_bus) {
        g_dbus_connection_unregister_object(a->bt_bus, a->bt_agent_id);
        a->bt_agent_id = 0;
        g_dbus_connection_call(a->bt_bus, BLUEZ_SERVICE, BLUEZ_AGENT_MANAGER_PATH,
                               BLUEZ_AGENT_MANAGER_IFACE, "UnregisterAgent",
                               g_variant_new("(o)", BLUEZ_AGENT_PATH),
                               NULL, G_DBUS_CALL_FLAGS_NONE,
                               BT_SET_TIMEOUT_MS, NULL, bt_ignore_cb, NULL);
    }
    if (a->bt_agent_info) {
        g_dbus_node_info_unref(a->bt_agent_info);
        a->bt_agent_info = NULL;
    }
}

static int create_anon_file(size_t size)
{
    int fd = memfd_create("jtnetworks", MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)size) == 0)
            return fd;
        close(fd);
    }

    const char *dir = getenv("XDG_RUNTIME_DIR");
    char path[512];
    snprintf(path, sizeof path, "%s/jtnetworks-XXXXXX",
             (dir && *dir) ? dir : "/tmp");
    fd = mkstemp(path);
    if (fd < 0)
        return -1;
    unlink(path);
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void shm_buffer_destroy(ShmBuf *b)
{
    if (b->buffer) {
        wl_buffer_destroy(b->buffer);
        b->buffer = NULL;
    }
    if (b->data) {
        munmap(b->data, b->size);
        b->data = NULL;
    }
    b->size = 0;
    b->width = b->height = 0;
    b->busy = b->retired = 0;
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    ShmBuf *b = data;
    b->busy = 0;
    if (b->retired)
        shm_buffer_destroy(b);
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static int shm_buffer_create(App *a, ShmBuf *b, int w, int h)
{
    if (w <= 0 || h <= 0 || w > INT32_MAX / 4)
        return -1;
    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    /* wl_shm_create_pool() takes an int32_t size. */
    if (size > INT32_MAX)
        return -1;
    int fd = create_anon_file(size);
    if (fd < 0)
        return -1;

    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return -1;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)size);
    if (!pool) {
        munmap(data, size);
        close(fd);
        return -1;
    }

    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!b->buffer) {
        munmap(data, size);
        return -1;
    }

    b->data = data;
    b->size = size;
    b->width = w;
    b->height = h;
    b->busy = 0;
    b->retired = 0;
    wl_buffer_add_listener(b->buffer, &buffer_listener, b);
    return 0;
}

static ShmBuf *next_buffer(App *a, int w, int h)
{
    for (int i = 0; i < NBUFS; i++) {
        ShmBuf *b = &a->bufs[i];
        if (b->buffer && !b->busy && !b->retired &&
            b->width == w && b->height == h)
            return b;
    }

    for (int i = 0; i < NBUFS; i++) {
        ShmBuf *b = &a->bufs[i];
        if (!b->buffer && shm_buffer_create(a, b, w, h) == 0)
            return b;
    }

    for (int i = 0; i < NBUFS; i++) {
        ShmBuf *b = &a->bufs[i];
        if (b->buffer && !b->busy && !b->retired) {
            shm_buffer_destroy(b);
            if (shm_buffer_create(a, b, w, h) == 0)
                return b;
        }
    }

    return NULL;
}

static int build_base_cache(App *a, int w, int h)
{
    if (a->base && (a->base_w != w || a->base_h != h)) {
        cairo_surface_destroy(a->base);
        a->base = NULL;
        a->base_w = a->base_h = 0;
    }
    if (!a->base) {
        a->base = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        if (cairo_surface_status(a->base) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(a->base);
            a->base = NULL;
            return 0;
        }
        a->base_w = w;
        a->base_h = h;
    }

    cairo_t *cr = cairo_create(a->base);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, R_(C_BG), G_(C_BG), B_(C_BG), 1.0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, a->scale, a->scale);

    a->ui.ambient_skip = 1;
    a->ui.base_skip_list = 1;
    paint_content(cr, &a->ui);
    a->ui.base_skip_list = 0;
    a->ui.ambient_skip = 0;

    cairo_destroy(cr);
    cairo_surface_flush(a->base);
    a->base_valid = 1;
    return 1;
}

static void ui_step(Ui *u, double dt);
static void request_frame(App *a);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    App *a = data;
    if (a->frame_cb == cb) a->frame_cb = NULL;
    wl_callback_destroy(cb);

    /* Advance all eased/decorative clocks on the compositor's presentation
     * clock. A clamped monotonic delta keeps motion smooth even when a frame
     * is delayed by input or a slow draw. */
    double now = mono_sec();
    double dt = now - a->last_anim_step;
    a->last_anim_step = now;
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.12) dt = 0.12;
    a->ui.t = now - a->t0;
    ui_step(&a->ui, dt);
    a->ui.deco_t += dt;

    if (rainbow_mode && accent_tick(now)) {
        mark_dirty(a);
        /* Do not request another callback here: the main loop only paints when
         * no frame callback is outstanding, and app_draw() re-arms the chain
         * after each submitted frame. */
    }
}

static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

static void request_frame(App *a)
{
    if (!a->surface || a->frame_cb)
        return;
    a->frame_cb = wl_surface_frame(a->surface);
    if (!a->frame_cb)
        return;
    wl_callback_add_listener(a->frame_cb, &frame_listener, a);
}

/* The ambient overlay normally sits on top of the cached UI. While the
 * adapter picker is open, clip it out of the menu rectangle so the menu stays
 * opaque without freezing the hero icons and rings behind it. */
static void paint_ambient_excluding_picker(cairo_t *cr, App *a)
{
    cairo_save(cr);
    if (a->ui.bt_picker_open && a->ui.adapter_count > 0) {
        double px, py, pw, ph;
        bt_picker_rect(&a->ui, &px, &py, &pw, &ph);
        cairo_rectangle(cr, 0.0, 0.0, WIN_W, WIN_H);
        cairo_rectangle(cr, px - 2.0, py - 2.0, pw + 4.0, ph + 4.0);
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
        cairo_clip(cr);
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
    }
    paint_ambient(cr, &a->ui);
    cairo_restore(cr);
}

static int app_draw(App *a, int use_cache)
{
    if (!a->configured || !a->surface || !a->shm)
        return 0;

    double wd = WIN_W * a->scale, hd = WIN_H * a->scale;
    if (!(wd >= 1.0 && hd >= 1.0 && wd <= 16384.0 && hd <= 16384.0))
        return 0;
    int w = (int)lround(wd);
    int h = (int)lround(hd);

    /* While the window is actively resizing, paint straight to the buffer.
     * Rebuilding the cached base surface at every intermediate size costs an
     * allocation plus a full copy per step; wait until the size settles, then
     * re-cache once for the idle animation. */
    double now = mono_sec();
    if (w != a->draw_w || h != a->draw_h) {
        a->draw_w = w;
        a->draw_h = h;
        a->resize_settle_at = now + 0.18;
        a->base_valid = 0;
    }
    int settled = now >= a->resize_settle_at;

    ShmBuf *b = next_buffer(a, w, h);
    if (!b)
        return 0;

    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        b->data, CAIRO_FORMAT_ARGB32, w, h, w * 4);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return 0;
    }

    cairo_t *cr = cairo_create(surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, R_(C_BG), G_(C_BG), B_(C_BG), 1.0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    if (use_cache && settled) {
        if (!a->base_valid || a->base_w != w || a->base_h != h) {
            if (!build_base_cache(a, w, h)) {
                cairo_destroy(cr);
                cairo_surface_destroy(surf);
                return 0;
            }
        }

        /* The cache is already at device resolution. */
        cairo_set_source_surface(cr, a->base, 0, 0);
        cairo_paint(cr);
        cairo_scale(cr, a->scale, a->scale);

        cairo_save(cr);
        cairo_rectangle(cr, 0.0, 0.0, WIN_W, WIN_H);
        cairo_clip(cr);
        if (!a->ui.connect_open && !a->ui.pair_open)
            paint_ambient_excluding_picker(cr, a);
        /* Rows are not in the base (see paint_list_overlay): draw them over
         * the cached frame so scrolling reuses the cache. */
        paint_list_overlay(cr, &a->ui);
        cairo_restore(cr);
    } else {
        a->base_valid = 0;
        cairo_scale(cr, a->scale, a->scale);
        a->ui.ambient_skip = 0;
        paint_content(cr, &a->ui);
    }

    if (a->keyboard_focused) {
        cairo_save(cr);
        cairo_rectangle(cr, 0.0, 0.0, WIN_W, WIN_H);
        cairo_clip(cr);
        paint_connect_caret(cr, &a->ui);
        paint_pair_caret(cr, &a->ui);
        cairo_restore(cr);
    }

    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);

    if (wl_surface_get_version(a->surface) >= 3)
        wl_surface_set_buffer_scale(a->surface, a->scale);
    wl_surface_attach(a->surface, b->buffer, 0, 0);
    wl_surface_damage(a->surface, 0, 0, (int)WIN_W, (int)WIN_H);
    request_frame(a);
    wl_surface_commit(a->surface);
    b->busy = 1;
    return 1;
}

static void recalc_scale(App *a)
{
    if (a->fixed_scale)
        return;

    int s = 0;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (a->outputs[i].output && a->outputs[i].entered &&
            a->outputs[i].scale > s)
            s = a->outputs[i].scale;
    }
    if (s < 1)
        s = 1;
    if (s > 3)
        s = 3;
    if (s == a->scale)
        return;

    a->scale = s;
    mark_dirty(a);
    if (a->surface && wl_surface_get_version(a->surface) >= 3)
        wl_surface_set_buffer_scale(a->surface, s);

    for (int i = 0; i < NBUFS; i++) {
        ShmBuf *b = &a->bufs[i];
        if (!b->buffer)
            continue;
        if (b->busy)
            b->retired = 1;
        else
            shm_buffer_destroy(b);
    }
}

/* ------------------------------------------------------------------ */
/*  Background Wi-Fi scan                                              */
/* ------------------------------------------------------------------ */

static void wifi_scan_cb(GObject *source, GAsyncResult *result,
                         gpointer user_data)
{
    App *a = user_data;
    GError *err = NULL;

    nm_device_wifi_request_scan_finish(NM_DEVICE_WIFI(source), result, &err);
    if (err)
        g_error_free(err);

    a->scan_pending = 0;
    a->ui.wifi_scanning = 0;
    if (a->net_pending > 0)
        a->net_pending--;
    read_wifi(&a->ui, a->nm);
    read_ip(&a->ui, a->nm);
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

/* Only user-initiated scans drive the spinner; startup and refresh scans
 * stay silent so the button is quiet until SCAN is actually pressed. */
static void request_wifi_scan(App *a, int animate)
{
    if (!a->nm || !a->ui.wifi_on)
        return;
    if (a->scan_pending) {
        /* A scan is already running; still give an explicit SCAN press its
         * visual feedback. */
        if (animate) {
            a->ui.wifi_scanning = 1;
            a->ui.wifi_scan_anim_until =
                a->ui.t + WIFI_SCAN_ANIM_MIN_SECONDS;
        }
        return;
    }
    NMDevice *dev = wifi_device(a->nm);
    if (!dev)
        return;

    a->scan_pending = 1;
    a->ui.wifi_scanning = animate ? 1 : 0;
    if (animate)
        a->ui.wifi_scan_anim_until =
            a->ui.t + WIFI_SCAN_ANIM_MIN_SECONDS;
    a->net_pending++;
    nm_device_wifi_request_scan_async(
        NM_DEVICE_WIFI(dev), a->net_cancel, wifi_scan_cb, a);
}

static void wifi_radio_cb(GObject *source, GAsyncResult *result,
                          gpointer user_data)
{
    App *a = user_data;
    GError *err = NULL;

    if (!nm_client_dbus_set_property_finish(
            NM_CLIENT(source), result, &err)) {
        if (err && !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            a->ui.wifi_msg_ok = 0;
            snprintf(a->ui.wifi_msg, sizeof a->ui.wifi_msg,
                     "Failed: %.145s", err->message);
            a->ui.wifi_msg_t = a->ui.t;
        }
        g_clear_error(&err);
    }

    if (a->net_pending > 0)
        a->net_pending--;
    if (a->ui.wifi_on)
        request_wifi_scan(a, 0);
    a->resync_at = mono_sec() + 0.5;
    mark_dirty(a);
}

static void set_wifi_radio(App *a, int on)
{
    a->ui.wifi_on = on;
    if (!a->nm) {
        a->ui.wifi_on = 0;
        a->ui.wifi_msg_ok = 0;
        snprintf(a->ui.wifi_msg, sizeof a->ui.wifi_msg,
                 "Failed: NetworkManager is not available.");
        a->ui.wifi_msg_t = a->ui.t;
        a->resync_at = mono_sec() + 0.5;
    } else {
        a->net_pending++;
        GVariant *value = g_variant_ref_sink(g_variant_new_boolean(on));
        nm_client_dbus_set_property(
            a->nm, NM_DBUS_PATH, NM_DBUS_INTERFACE, "WirelessEnabled",
            value, -1, a->net_cancel, wifi_radio_cb, a);
        g_variant_unref(value);
    }
    mark_dirty(a);
}

/* ------------------------------------------------------------------ */
/*  Wi-Fi connection                                                   */
/* ------------------------------------------------------------------ */

static int wifi_is_secure(const WifiNet *n)
{
    if (!n->security[0])
        return 0;
    if (!strcasecmp(n->security, "open") ||
        !strcasecmp(n->security, "none") ||
        !strcasecmp(n->security, "owe") ||
        !strcmp(n->security, "--"))
        return 0;
    return 1;
}

typedef struct {
    App *a;
    NMConnection *conn;
    NMActiveConnection *ac;
    guint state_id;
    guint timeout_id;
    char uuid[64];
} WifiConnectOp;

static void wifi_connect_delete_cb(GObject *source, GAsyncResult *result,
                                   gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    nm_remote_connection_delete_finish(
        NM_REMOTE_CONNECTION(source), result, &err);
    g_clear_error(&err);
}

static void wifi_connect_drop_profile(WifiConnectOp *op)
{
    if (!op->uuid[0] || !op->a->nm)
        return;
    NMRemoteConnection *rc =
        nm_client_get_connection_by_uuid(op->a->nm, op->uuid);
    if (rc)
        nm_remote_connection_delete_async(
            rc, op->a->net_cancel, wifi_connect_delete_cb, NULL);
}

static void wifi_connect_op_free(WifiConnectOp *op)
{
    if (op->ac && op->state_id)
        g_signal_handler_disconnect(op->ac, op->state_id);
    if (op->timeout_id)
        g_source_remove(op->timeout_id);

    App *a = op->a;
    g_clear_object(&op->ac);
    g_clear_object(&op->conn);
    if (a->net_pending > 0)
        a->net_pending--;
    g_free(op);
}

static void wifi_connect_finish(WifiConnectOp *op, const char *reason)
{
    App *a = op->a;
    Ui *u = &a->ui;

    u->connect_busy = 0;
    if (!reason) {
        u->connect_open = 0;
        u->connect_idx = -1;
        u->connect_secure = 0;
        u->connect_focus = 0;
        u->connect_msg[0] = 0;
        memset(u->connect_pass, 0, sizeof u->connect_pass);
        a->resync_at = mono_sec() + 0.35;
    } else {
        u->connect_caret_t = u->t;
        snprintf(u->connect_msg, sizeof u->connect_msg,
                 "Failed: %.145s", reason);
        wifi_connect_drop_profile(op);
    }

    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
    wifi_connect_op_free(op);
}

static gboolean wifi_connect_timeout_cb(gpointer user_data)
{
    WifiConnectOp *op = user_data;
    op->timeout_id = 0;
    wifi_connect_finish(op, "Connection timed out.");
    return G_SOURCE_REMOVE;
}

static void wifi_connect_state_cb(NMActiveConnection *ac, GParamSpec *pspec,
                                  gpointer user_data)
{
    (void)pspec;
    WifiConnectOp *op = user_data;
    NMActiveConnectionState state = nm_active_connection_get_state(ac);

    if (state == NM_ACTIVE_CONNECTION_STATE_ACTIVATED) {
        wifi_connect_finish(op, NULL);
    } else if (state == NM_ACTIVE_CONNECTION_STATE_DEACTIVATED) {
        wifi_connect_finish(op, "Could not connect to the network.");
    }
}

static void wifi_connect_cb(GObject *source, GAsyncResult *result,
                            gpointer user_data)
{
    WifiConnectOp *op = user_data;
    App *a = op->a;
    GError *err = NULL;

    NMActiveConnection *ac =
        nm_client_add_and_activate_connection_finish(
            NM_CLIENT(source), result, &err);

    if (!ac) {
        const char *reason = err && err->message ? err->message :
                             "Could not connect to the network.";
        wifi_connect_finish(op, reason);
        g_clear_error(&err);
        return;
    }
    g_clear_error(&err);

    const char *ac_uuid = nm_active_connection_get_uuid(ac);
    if (ac_uuid && ac_uuid[0])
        snprintf(op->uuid, sizeof op->uuid, "%s", ac_uuid);

    op->ac = ac;
    op->state_id = g_signal_connect(ac, "notify::state",
                                    G_CALLBACK(wifi_connect_state_cb), op);
    op->timeout_id = g_timeout_add_seconds(30, wifi_connect_timeout_cb, op);

    a->ui.connect_msg[0] = 0;
    snprintf(a->ui.connect_msg, sizeof a->ui.connect_msg,
             "Connecting to network…");
    mark_dirty(a);

    NMActiveConnectionState state = nm_active_connection_get_state(ac);
    if (state == NM_ACTIVE_CONNECTION_STATE_ACTIVATED)
        wifi_connect_finish(op, NULL);
    else if (state == NM_ACTIVE_CONNECTION_STATE_DEACTIVATED)
        wifi_connect_finish(op, "Could not connect to the network.");
}

static void start_wifi_connect(App *a)
{
    Ui *u = &a->ui;
    if (!u->connect_open || u->connect_busy)
        return;
    if (!a->nm || !a->ui.wifi_on) {
        snprintf(u->connect_msg, sizeof u->connect_msg,
                 "Failed: NetworkManager is not available.");
        mark_dirty(a);
        return;
    }

    NMDevice *dev = wifi_device(a->nm);
    if (!dev) {
        snprintf(u->connect_msg, sizeof u->connect_msg,
                 "Failed: no Wi-Fi device is available.");
        mark_dirty(a);
        return;
    }

    if (u->connect_secure && !u->connect_pass[0]) {
        snprintf(u->connect_msg, sizeof u->connect_msg,
                 "Enter the network password.");
        mark_dirty(a);
        return;
    }

    int owe = strstr(u->connect_security, "OWE") != NULL;

    char ssid[96];
    char pass[128];
    snprintf(ssid, sizeof ssid, "%s", u->connect_ssid);
    snprintf(pass, sizeof pass, "%s", u->connect_pass);

    /* Resolve the specific BSSID from the real SSID bytes when available;
     * the display string is only a fallback for profiles without an AP. */
    NMAccessPoint *ap = wifi_ap_by_raw_ssid(dev, u->connect_ssid_raw,
                                            u->connect_ssid_len);
    if (!ap)
        ap = wifi_ap_by_ssid(dev, ssid);
    char ap_path[128] = "";
    if (ap) {
        const char *path = nm_object_get_path(NM_OBJECT(ap));
        if (path)
            snprintf(ap_path, sizeof ap_path, "%s", path);
    }

    NMConnection *conn = nm_simple_connection_new();
    NMSettingConnection *sc =
        NM_SETTING_CONNECTION(nm_setting_connection_new());
    char *uuid = g_uuid_string_random();
    g_object_set(sc,
                 NM_SETTING_CONNECTION_ID, ssid,
                 NM_SETTING_CONNECTION_UUID, uuid,
                 NM_SETTING_CONNECTION_TYPE, NM_SETTING_WIRELESS_SETTING_NAME,
                 NM_SETTING_CONNECTION_AUTOCONNECT, TRUE,
                 NULL);
    nm_connection_add_setting(conn, NM_SETTING(sc));

    NMSettingWireless *sw =
        NM_SETTING_WIRELESS(nm_setting_wireless_new());
    /* For an in-range AP we have the real SSID bytes; the display string
     * may be escaped, which would create a profile for the wrong network. */
    GBytes *ssid_bytes = u->connect_ssid_len > 0
        ? g_bytes_new(u->connect_ssid_raw, u->connect_ssid_len)
        : g_bytes_new(ssid, strlen(ssid));
    g_object_set(sw, NM_SETTING_WIRELESS_SSID, ssid_bytes, NULL);
    g_bytes_unref(ssid_bytes);
    nm_connection_add_setting(conn, NM_SETTING(sw));

    if (u->connect_secure || owe) {
        NMSettingWirelessSecurity *ssec =
            NM_SETTING_WIRELESS_SECURITY(nm_setting_wireless_security_new());
        if (owe) {
            g_object_set(ssec,
                         NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, "owe",
                         NULL);
        } else if (strstr(u->connect_security, "WEP")) {
            g_object_set(ssec,
                         NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, "none",
                         NM_SETTING_WIRELESS_SECURITY_WEP_KEY0, pass,
                         NM_SETTING_WIRELESS_SECURITY_WEP_KEY_TYPE,
                         NM_WEP_KEY_TYPE_PASSPHRASE,
                         NULL);
        } else {
            const char *key_mgmt =
                ap_is_sae_only(ap) ? "sae" : "wpa-psk";
            g_object_set(ssec,
                         NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, key_mgmt,
                         NM_SETTING_WIRELESS_SECURITY_PSK, pass,
                         NULL);
        }
        nm_connection_add_setting(conn, NM_SETTING(ssec));
    }

    WifiConnectOp *op = g_new0(WifiConnectOp, 1);
    op->a = a;
    op->conn = conn;
    snprintf(op->uuid, sizeof op->uuid, "%s", uuid);
    g_free(uuid);

    u->connect_busy = 1;
    snprintf(u->connect_msg, sizeof u->connect_msg,
             "Connecting to network…");
    a->net_pending++;
    nm_client_add_and_activate_connection_async(
        a->nm, conn, dev, ap_path[0] ? ap_path : NULL,
        a->net_cancel, wifi_connect_cb, op);
    mark_dirty(a);
}

typedef struct {
    App *a;
    int kind;
    int row;
    int pending;
    NMActiveConnection *ac;
    guint state_id;
    guint timeout_id;
    char name[96];
} WifiActionOp;

static void wifi_action_op_free(WifiActionOp *op)
{
    if (op->ac && op->state_id)
        g_signal_handler_disconnect(op->ac, op->state_id);
    if (op->timeout_id)
        g_source_remove(op->timeout_id);
    g_clear_object(&op->ac);

    App *a = op->a;
    if (op->pending && a->net_pending > 0)
        a->net_pending--;
    g_free(op);
}

static void wifi_action_done(WifiActionOp *op, GError *err)
{
    App *a = op->a;
    Ui *u = &a->ui;

    if (!err) {
        u->wifi_msg_ok = 1;
        if (op->kind == WIFI_ACTION_DISCONNECT)
            snprintf(u->wifi_msg, sizeof u->wifi_msg,
                     "Disconnected from %s", op->name);
        else if (op->kind == WIFI_ACTION_FORGET)
            snprintf(u->wifi_msg, sizeof u->wifi_msg,
                     "Forgot %s", op->name);
        else
            snprintf(u->wifi_msg, sizeof u->wifi_msg,
                     "Connected to %s", op->name);
    } else {
        u->wifi_msg_ok = 0;
        const char *msg = err->message && err->message[0] ?
                          err->message : "NetworkManager operation failed.";
        snprintf(u->wifi_msg, sizeof u->wifi_msg,
                 "Failed: %.145s", msg);
        g_error_free(err);
    }

    u->wifi_action_kind = WIFI_ACTION_NONE;
    u->wifi_action_row = -1;
    u->wifi_msg_t = u->t;
    a->resync_at = mono_sec() + (u->wifi_msg_ok ? 0.35 : 1.0);

    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
    wifi_action_op_free(op);
}

static gboolean wifi_action_timeout_cb(gpointer user_data)
{
    WifiActionOp *op = user_data;
    op->timeout_id = 0;
    if (op->ac && op->a->nm)
        nm_client_deactivate_connection_async(
            op->a->nm, op->ac, op->a->net_cancel, NULL, NULL);

    GError *err = g_error_new_literal(NM_DEVICE_ERROR,
                                      NM_DEVICE_ERROR_NOT_ACTIVE,
                                      "Activation timed out.");
    wifi_action_done(op, err);
    return G_SOURCE_REMOVE;
}

static void wifi_action_state_cb(NMActiveConnection *ac, GParamSpec *pspec,
                                 gpointer user_data)
{
    (void)pspec;
    WifiActionOp *op = user_data;
    NMActiveConnectionState state = nm_active_connection_get_state(ac);

    if (state == NM_ACTIVE_CONNECTION_STATE_ACTIVATED) {
        wifi_action_done(op, NULL);
    } else if (state == NM_ACTIVE_CONNECTION_STATE_DEACTIVATED) {
        GError *err = g_error_new_literal(
            NM_DEVICE_ERROR, NM_DEVICE_ERROR_NOT_ACTIVE,
            "Could not activate the saved network.");
        wifi_action_done(op, err);
    }
}

static void wifi_disconnect_cb(GObject *source, GAsyncResult *result,
                               gpointer user_data)
{
    WifiActionOp *op = user_data;
    GError *err = NULL;
    gboolean ok = nm_client_deactivate_connection_finish(
        NM_CLIENT(source), result, &err);
    if (!ok && !err)
        err = g_error_new_literal(NM_DEVICE_ERROR, NM_DEVICE_ERROR_FAILED,
                                  "Could not disconnect the network.");
    wifi_action_done(op, ok ? NULL : err);
}

static void wifi_forget_cb(GObject *source, GAsyncResult *result,
                           gpointer user_data)
{
    WifiActionOp *op = user_data;
    GError *err = NULL;
    gboolean ok = nm_remote_connection_delete_finish(
        NM_REMOTE_CONNECTION(source), result, &err);
    if (!ok && !err)
        err = g_error_new_literal(NM_CONNECTION_ERROR,
                                  NM_CONNECTION_ERROR_FAILED,
                                  "Could not delete the saved profile.");
    wifi_action_done(op, ok ? NULL : err);
}

static void wifi_activate_cb(GObject *source, GAsyncResult *result,
                             gpointer user_data)
{
    WifiActionOp *op = user_data;
    GError *err = NULL;
    NMActiveConnection *ac = nm_client_activate_connection_finish(
        NM_CLIENT(source), result, &err);
    if (!ac) {
        if (!err)
            err = g_error_new_literal(
                NM_DEVICE_ERROR, NM_DEVICE_ERROR_FAILED,
                "Could not activate the saved network.");
        wifi_action_done(op, err);
        return;
    }
    g_clear_error(&err);

    op->ac = ac;
    op->state_id = g_signal_connect(ac, "notify::state",
                                    G_CALLBACK(wifi_action_state_cb), op);
    op->timeout_id = g_timeout_add_seconds(30, wifi_action_timeout_cb, op);

    NMActiveConnectionState state = nm_active_connection_get_state(ac);
    if (state == NM_ACTIVE_CONNECTION_STATE_ACTIVATED) {
        wifi_action_done(op, NULL);
    } else if (state == NM_ACTIVE_CONNECTION_STATE_DEACTIVATED) {
        GError *e = g_error_new_literal(
            NM_DEVICE_ERROR, NM_DEVICE_ERROR_NOT_ACTIVE,
            "Could not activate the saved network.");
        wifi_action_done(op, e);
    } else {
        App *a = op->a;
        a->ui.wifi_msg_ok = 1;
        snprintf(a->ui.wifi_msg, sizeof a->ui.wifi_msg,
                 "Connecting to %s…", op->name);
        a->ui.wifi_msg_t = a->ui.t;
        mark_dirty(a);
    }
}

static void start_wifi_action(App *a, int kind, int row)
{
    Ui *u = &a->ui;
    if (!u->wifi_on || !a->nm || u->connect_open || u->connect_busy ||
        u->wifi_action_kind != WIFI_ACTION_NONE ||
        a->bt_op != NULL ||
        row < 0 || row >= u->net_count)
        return;

    WifiNet *n = &u->nets[row];
    NMDevice *dev = wifi_device(a->nm);

    WifiActionOp *op = g_new0(WifiActionOp, 1);
    op->a = a;
    op->kind = kind;
    op->row = row;
    snprintf(op->name, sizeof op->name, "%s", n->ssid);

    const char *uuid = n->uuid[0] ? n->uuid :
                       (n->connected ? u->wifi_uuid : "");

    if (kind == WIFI_ACTION_DISCONNECT) {
        NMActiveConnection *ac = wifi_active_connection(a->nm);
        if (!ac || !dev) {
            GError *err = g_error_new_literal(
                NM_DEVICE_ERROR, NM_DEVICE_ERROR_NOT_ACTIVE,
                "No active Wi-Fi connection to disconnect.");
            wifi_action_done(op, err);
            return;
        }
        u->wifi_action_kind = kind;
        u->wifi_action_row = row;
        snprintf(u->wifi_action_ssid, sizeof u->wifi_action_ssid,
                 "%s", n->ssid);
        u->wifi_msg[0] = 0;
        op->pending = 1;
        a->net_pending++;
        mark_dirty(a);
        nm_client_deactivate_connection_async(
            a->nm, ac, a->net_cancel, wifi_disconnect_cb, op);
        return;
    }

    NMRemoteConnection *rc = uuid[0] ?
        nm_client_get_connection_by_uuid(a->nm, uuid) : NULL;
    if (!rc) {
        GError *err = g_error_new_literal(
            NM_CONNECTION_ERROR, NM_CONNECTION_ERROR_FAILED,
            "The saved network profile is no longer available.");
        wifi_action_done(op, err);
        return;
    }

    if (kind == WIFI_ACTION_FORGET) {
        u->wifi_action_kind = kind;
        u->wifi_action_row = row;
        snprintf(u->wifi_action_ssid, sizeof u->wifi_action_ssid,
                 "%s", n->ssid);
        u->wifi_msg[0] = 0;
        op->pending = 1;
        a->net_pending++;
        mark_dirty(a);
        nm_remote_connection_delete_async(
            rc, a->net_cancel, wifi_forget_cb, op);
        return;
    }

    if (!dev) {
        GError *err = g_error_new_literal(
            NM_DEVICE_ERROR, NM_DEVICE_ERROR_FAILED,
            "No Wi-Fi device is available.");
        wifi_action_done(op, err);
        return;
    }

    NMAccessPoint *ap = NULL;
    if (n->ap_path[0])
        ap = nm_device_wifi_get_access_point_by_path(
            NM_DEVICE_WIFI(dev), n->ap_path);
    if (!ap)
        ap = wifi_ap_by_raw_ssid(dev, n->ssid_raw, n->ssid_len);
    if (!ap)
        ap = wifi_ap_by_ssid(dev, n->ssid);
    const char *specific = ap ? nm_object_get_path(NM_OBJECT(ap)) : NULL;

    u->wifi_action_kind = kind;
    u->wifi_action_row = row;
    snprintf(u->wifi_action_ssid, sizeof u->wifi_action_ssid,
             "%s", n->ssid);
    u->wifi_msg[0] = 0;
    op->pending = 1;
    a->net_pending++;
    mark_dirty(a);
    nm_client_activate_connection_async(
        a->nm, NM_CONNECTION(rc), dev, specific,
        a->net_cancel, wifi_activate_cb, op);
}

/* ---- protocol listeners ------------------------------------------ */

static void shm_format(void *data, struct wl_shm *shm, uint32_t format)
{
    (void)shm;
    App *a = data;
    if (format == WL_SHM_FORMAT_ARGB8888)
        a->has_argb = 1;
}

static const struct wl_shm_listener shm_listener = {
    .format = shm_format,
};

static void wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void xdg_surface_configure(void *data, struct xdg_surface *xs,
                                  uint32_t serial)
{
    App *a = data;
    xdg_surface_ack_configure(xs, serial);
    a->configured = 1;
    mark_dirty(a);
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *t,
                               int32_t width, int32_t height,
                               struct wl_array *states)
{
    App *a = data;
    (void)t;

    int maximized = 0;
    int fullscreen = 0;
    uint32_t *state;
    wl_array_for_each(state, states) {
        if (*state == XDG_TOPLEVEL_STATE_MAXIMIZED)
            maximized = 1;
        else if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN)
            fullscreen = 1;
    }

    int was_maximized = a->state_maximized;
    a->state_maximized = maximized;

    if (!maximized && !fullscreen && was_maximized &&
        a->state_w > 0 && a->state_h > 0) {
        /* Leaving maximized: reapply the size saved before maximizing. */
        WIN_W = a->state_w;
        WIN_H = a->state_h;
    } else if (width > 0 && height > 0) {
        WIN_W = width;
        WIN_H = height;
        if (!maximized && !fullscreen) {
            a->state_w = width;
            a->state_h = height;
        }
    }
    if (a->xdg_surface)
        xdg_surface_set_window_geometry(a->xdg_surface, 0, 0,
                                        (int)WIN_W, (int)WIN_H);
    mark_dirty(a);
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)t;
    App *a = data;
    a->quit = 1;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

static void decoration_configure(void *data,
                                 struct zxdg_toplevel_decoration_v1 *dec,
                                 uint32_t mode)
{
    (void)data; (void)dec; (void)mode;
}

static const struct zxdg_toplevel_decoration_v1_listener decoration_listener = {
    .configure = decoration_configure,
};

static void output_geometry(void *data, struct wl_output *output,
                            int32_t x, int32_t y, int32_t pw, int32_t ph,
                            int32_t subpixel, const char *make,
                            const char *model, int32_t transform)
{
    (void)data; (void)output; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh)
{
    (void)data; (void)output; (void)flags;
    (void)width; (void)height; (void)refresh;
}

static void output_done(void *data, struct wl_output *output)
{
    (void)data; (void)output;
}

static void output_scale(void *data, struct wl_output *output, int32_t factor)
{
    (void)output;
    Output *o = data;
    if (factor < 1)
        factor = 1;
    o->scale = factor;
    if (o->entered)
        recalc_scale(o->app);
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

static void surface_enter(void *data, struct wl_surface *surface,
                          struct wl_output *output)
{
    (void)surface;
    App *a = data;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (a->outputs[i].output && a->outputs[i].output == output) {
            a->outputs[i].entered = 1;
            break;
        }
    }
    recalc_scale(a);
}

static void surface_leave(void *data, struct wl_surface *surface,
                          struct wl_output *output)
{
    (void)surface;
    App *a = data;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (a->outputs[i].output && a->outputs[i].output == output) {
            a->outputs[i].entered = 0;
            break;
        }
    }
    recalc_scale(a);
}

static const struct wl_surface_listener surface_listener = {
    .enter = surface_enter,
    .leave = surface_leave,
};

/* ---- hit testing -------------------------------------------------- */

static int hit_toggle(double x, double y)
{
    return x >= TOGGLE_X - 4.0 && x <= TOGGLE_X + TOGGLE_W + 4.0 &&
           y >= TOGGLE_Y - 4.0 && y <= TOGGLE_Y + TOGGLE_H + 4.0;
}

static int hit_nav(double x, double y)
{
    if (x < 26.0 || x > 202.0)
        return -1;
    if (y >= 114.0 && y <= 160.0)
        return TAB_WIFI;
    if (y >= 168.0 && y <= 214.0)
        return TAB_BLUETOOTH;
    return -1;
}

static int hit_scan(App *a, double x, double y)
{
    return a->ui.tab == TAB_WIFI && a->ui.wifi_on &&
           x >= LIST_RIGHT - 78.0 && x <= LIST_RIGHT &&
           y >= SECTION_Y - 6.0 && y <= SECTION_Y + 22.0;
}

static int hit_pair(App *a, double x, double y)
{
    return a->ui.tab == TAB_BLUETOOTH && a->ui.bt_on &&
           x >= LIST_RIGHT - 92.0 && x <= LIST_RIGHT &&
           y >= SECTION_Y - 6.0 && y <= SECTION_Y + 22.0;
}

static int hit_bt_discoverable(App *a, double x, double y)
{
    Ui *u = &a->ui;
    if (u->tab != TAB_BLUETOOTH || !u->bt_on || !u->bt_adapter_id[0])
        return 0;
    return x >= HERO_DISCOVERABLE_X - 2.0 &&
           x <= HERO_DISCOVERABLE_X + HERO_DISCOVERABLE_HIT_W &&
           y >= HERO_STAT_VALUE_Y - 2.0 &&
           y <= HERO_STAT_VALUE_Y + HERO_DISCOVERABLE_HIT_H;
}

/* Returns 1 for the hero ADAPTER stat, 2 for the bottom adapter card. */
static int hit_bt_adapter(App *a, double x, double y)
{
    Ui *u = &a->ui;
    if (u->tab != TAB_BLUETOOTH)
        return 0;
    if (x >= HERO_STAT_X - 4.0 &&
        x <= HERO_STAT_X + HERO_ADAPTER_HIT_W &&
        y >= HERO_ADAPTER_HIT_Y && y <= HERO_ADAPTER_HIT_Y + HERO_ADAPTER_HIT_H)
        return 1;
    if (bt_adapter_card_visible(u) &&
        x >= CONTENT_X && x <= CONTENT_X + LIST_W &&
        y >= BT_ADAPTER_CARD_Y &&
        y <= BT_ADAPTER_CARD_Y + BT_ADAPTER_CARD_H)
        return 2;
    return 0;
}

static int hit_bt_picker_item(App *a, double x, double y)
{
    Ui *u = &a->ui;
    if (!u->bt_picker_open || u->adapter_count <= 0)
        return -1;
    double px, py, pw, ph;
    bt_picker_rect(u, &px, &py, &pw, &ph);
    (void)ph;
    if (x < px || x > px + pw || y < py || y > py + ph)
        return -1;
    double iy = y - (py + BT_PICKER_HEADER_H);
    if (iy < 0.0)
        return -1;
    int idx = (int)(iy / BT_PICKER_ITEM_H);
    if (idx < 0 || idx >= u->adapter_count)
        return -1;
    /* Ignore the few pixels of bottom padding under the last row. */
    if (iy - idx * BT_PICKER_ITEM_H > 30.0)
        return -1;
    return idx;
}

static int hit_enable(App *a, double x, double y)
{
    int off = (a->ui.tab == TAB_WIFI) ? !a->ui.wifi_on : !a->ui.bt_on;
    if (!off)
        return 0;
    double bw = (a->ui.tab == TAB_WIFI) ? 158.0 : 190.0;
    double cx = CONTENT_X + CONTENT_W / 2.0;
    return x >= cx - bw / 2.0 && x <= cx + bw / 2.0 &&
           y >= LIST_Y + 162.0 && y <= LIST_Y + 200.0;
}

static int hit_row(App *a, double x, double y)
{
    int on = (a->ui.tab == TAB_WIFI) ? a->ui.wifi_on : a->ui.bt_on;
    int count = (a->ui.tab == TAB_WIFI) ? a->ui.net_count :
                (a->ui.bt_count + a->ui.bt_found_count);
    if (!on || count <= 0)
        return -1;
    if (x < CONTENT_X || x > LIST_RIGHT)
        return -1;
    if (y < LIST_Y || y >= LIST_Y + LIST_VIEW_H)
        return -1;
    double vy = y - LIST_Y + a->ui.list_scroll;
    int idx = (int)(vy / ROW_STRIDE);
    double local = vy - idx * ROW_STRIDE;
    if (local > ROW_H || idx < 0 || idx >= count)
        return -1;
    return idx;
}

static int hit_row_action(const Ui *u, int row, double x, double y)
{
    if (row < 0)
        return WIFI_ACTION_NONE;

    double ay = LIST_Y - u->list_scroll + row * ROW_STRIDE +
                ROW_ACTION_Y_OFF;
    if (y < ay || y > ay + ROW_ACTION_H)
        return WIFI_ACTION_NONE;

    double right = LIST_RIGHT - ROW_ACTION_RIGHT_PAD;
    double ax, aw;

    if (u->tab == TAB_WIFI) {
        if (row >= u->net_count)
            return WIFI_ACTION_NONE;
        if (u->wifi_action_kind != WIFI_ACTION_NONE &&
            u->wifi_action_row == row)
            return WIFI_ACTION_NONE;

        const WifiNet *n = &u->nets[row];
        if (!n->connected && !n->saved)
            return WIFI_ACTION_NONE;

        if (n->connected) {
            row_action_rect(WIFI_ACTION_DISCONNECT, right, ay, &ax, &aw);
            if (x >= ax && x <= ax + aw)
                return WIFI_ACTION_DISCONNECT;
        }
        if (n->saved || n->connected) {
            row_action_rect(WIFI_ACTION_FORGET, right, ay, &ax, &aw);
            if (x >= ax && x <= ax + aw)
                return WIFI_ACTION_FORGET;
        }
    } else {
        if (u->bt_action_kind != BT_ACTION_NONE &&
            u->bt_action_row == row)
            return WIFI_ACTION_NONE;

        if (row >= u->bt_count) {
            /* Discovered rows offer a direct CONNECT as well as PAIR. */
            if (row >= u->bt_count + u->bt_found_count)
                return WIFI_ACTION_NONE;
            bt_row_action_rect(u, row, BT_ACTION_CONNECT, right, ay,
                               &ax, &aw);
            if (x >= ax && x <= ax + aw)
                return BT_ACTION_CONNECT;
            bt_row_action_rect(u, row, BT_ACTION_PAIR, right, ay, &ax, &aw);
            if (x >= ax && x <= ax + aw)
                return BT_ACTION_PAIR;
            return WIFI_ACTION_NONE;
        }

        const BtDev *d = &u->bt[row];
        int main_kind = d->connected ? BT_ACTION_DISCONNECT :
                                       BT_ACTION_CONNECT;
        bt_row_action_rect(u, row, main_kind, right, ay, &ax, &aw);
        if (x >= ax && x <= ax + aw)
            return main_kind;
        if (bt_row_trust_visible(u, row)) {
            bt_row_action_rect(u, row, BT_ACTION_TRUST, right, ay,
                               &ax, &aw);
            if (x >= ax && x <= ax + aw)
                return BT_ACTION_TRUST;
        }
        bt_row_action_rect(u, row, BT_ACTION_FORGET, right, ay, &ax, &aw);
        if (x >= ax && x <= ax + aw)
            return BT_ACTION_FORGET;
    }
    return WIFI_ACTION_NONE;
}

static int hit_connect_card(double x, double y)
{
    return x >= MODAL_X && x <= MODAL_X + MODAL_W &&
           y >= MODAL_Y && y <= MODAL_Y + MODAL_H;
}

static int hit_connect_field(App *a, double x, double y)
{
    return a->ui.connect_open &&
           x >= MODAL_X + MODAL_PAD &&
           x <= MODAL_X + MODAL_W - MODAL_PAD &&
           y >= MODAL_FIELD_Y && y <= MODAL_FIELD_Y + MODAL_FIELD_H;
}

static int hit_connect_cancel(App *a, double x, double y)
{
    return a->ui.connect_open &&
           x >= MODAL_X + MODAL_PAD &&
           x <= MODAL_X + MODAL_PAD + MODAL_BTN_W &&
           y >= MODAL_BTN_Y && y <= MODAL_BTN_Y + MODAL_BTN_H;
}

static int hit_connect_submit(App *a, double x, double y)
{
    double bx = MODAL_X + MODAL_W - MODAL_PAD - MODAL_BTN_W;
    return a->ui.connect_open &&
           x >= bx && x <= bx + MODAL_BTN_W &&
           y >= MODAL_BTN_Y && y <= MODAL_BTN_Y + MODAL_BTN_H;
}

static int update_hover(App *a)
{
    double x = a->pointer_x;
    double y = a->pointer_y;
    int changed = 0;

#define SET_HOVER(field, value)                    \
    do {                                           \
        int v_ = (value);                          \
        if (a->ui.field != v_) {                   \
            a->ui.field = v_;                      \
            changed = 1;                           \
        }                                          \
    } while (0)

    /* The pairing popup is the top layer: it can be raised while a Wi-Fi
     * connect dialog is open, so it owns hover/keyboard input first. */
    if (a->ui.pair_open) {
        SET_HOVER(hover_nav, -1);
        SET_HOVER(hover_toggle, 0);
        SET_HOVER(hover_scan, 0);
        SET_HOVER(hover_pair, 0);
        SET_HOVER(hover_enable, 0);
        SET_HOVER(hover_bt_discoverable, 0);
        SET_HOVER(hover_bt_adapter, 0);
        SET_HOVER(hover_bt_adapter_card, 0);
        SET_HOVER(bt_picker_item, -1);
        SET_HOVER(bt_picker_key_item, -1);
        SET_HOVER(hover_row, -1);
        SET_HOVER(hover_row_action, WIFI_ACTION_NONE);
        SET_HOVER(hover_row_action_idx, -1);
        SET_HOVER(hover_connect_field, 0);
        SET_HOVER(hover_connect_cancel, 0);
        SET_HOVER(hover_connect_submit, 0);
        SET_HOVER(hover_pair_field, hit_pair_field(a, x, y));
        SET_HOVER(hover_pair_cancel, hit_pair_cancel(a, x, y));
        SET_HOVER(hover_pair_confirm, hit_pair_confirm(a, x, y));
        return changed;
    }

    if (a->ui.connect_open) {
        SET_HOVER(hover_nav, -1);
        SET_HOVER(hover_toggle, 0);
        SET_HOVER(hover_scan, 0);
        SET_HOVER(hover_pair, 0);
        SET_HOVER(hover_enable, 0);
        SET_HOVER(hover_bt_discoverable, 0);
        SET_HOVER(hover_bt_adapter, 0);
        SET_HOVER(hover_bt_adapter_card, 0);
        SET_HOVER(bt_picker_item, -1);
        SET_HOVER(bt_picker_key_item, -1);
        SET_HOVER(hover_row, -1);
        SET_HOVER(hover_row_action, WIFI_ACTION_NONE);
        SET_HOVER(hover_row_action_idx, -1);
        SET_HOVER(hover_connect_field, hit_connect_field(a, x, y));
        SET_HOVER(hover_connect_cancel, hit_connect_cancel(a, x, y));
        SET_HOVER(hover_connect_submit, hit_connect_submit(a, x, y));
        return changed;
    }

    if (a->ui.bt_picker_open) {
        int adapter_hit = hit_bt_adapter(a, x, y);
        int picker_hit = hit_bt_picker_item(a, x, y);
        /* Pointer hover wins while it is over the menu; otherwise keep the
         * keyboard selection so hover refreshes cannot erase it. */
        int picker_item = picker_hit >= 0 ? picker_hit :
                                            a->ui.bt_picker_key_item;
        SET_HOVER(hover_nav, -1);
        SET_HOVER(hover_toggle, 0);
        SET_HOVER(hover_scan, 0);
        SET_HOVER(hover_pair, 0);
        SET_HOVER(hover_enable, 0);
        SET_HOVER(hover_bt_discoverable, 0);
        SET_HOVER(hover_bt_adapter, adapter_hit == 1);
        SET_HOVER(hover_bt_adapter_card, adapter_hit == 2);
        SET_HOVER(bt_picker_item, picker_item);
        SET_HOVER(hover_row, -1);
        SET_HOVER(hover_row_action, WIFI_ACTION_NONE);
        SET_HOVER(hover_row_action_idx, -1);
        SET_HOVER(hover_connect_field, 0);
        SET_HOVER(hover_connect_cancel, 0);
        SET_HOVER(hover_connect_submit, 0);
        SET_HOVER(hover_pair_field, 0);
        SET_HOVER(hover_pair_cancel, 0);
        SET_HOVER(hover_pair_confirm, 0);
        return changed;
    }

    SET_HOVER(hover_nav, hit_nav(x, y));
    SET_HOVER(hover_toggle, hit_toggle(x, y));
    SET_HOVER(hover_scan, hit_scan(a, x, y));
    SET_HOVER(hover_pair, hit_pair(a, x, y));
    SET_HOVER(hover_enable, hit_enable(a, x, y));
    SET_HOVER(hover_bt_discoverable, hit_bt_discoverable(a, x, y));
    int adapter_hit = hit_bt_adapter(a, x, y);
    SET_HOVER(hover_bt_adapter, adapter_hit == 1);
    SET_HOVER(hover_bt_adapter_card, adapter_hit == 2);
    SET_HOVER(bt_picker_item, -1);
    SET_HOVER(bt_picker_key_item, -1);
    int row = hit_row(a, x, y);
    int row_action = hit_row_action(&a->ui, row, x, y);
    SET_HOVER(hover_row, row);
    SET_HOVER(hover_row_action, row_action);
    SET_HOVER(hover_row_action_idx,
              row_action != WIFI_ACTION_NONE ? row : -1);
    SET_HOVER(hover_connect_field, hit_connect_field(a, x, y));
    SET_HOVER(hover_connect_cancel, hit_connect_cancel(a, x, y));
    SET_HOVER(hover_connect_submit, hit_connect_submit(a, x, y));
    SET_HOVER(hover_pair_field, 0);
    SET_HOVER(hover_pair_cancel, 0);
    SET_HOVER(hover_pair_confirm, 0);

#undef SET_HOVER
    return changed;
}

static void update_cursor(App *a)
{
    if (!a->cursor_shape_manager || !a->pointer)
        return;
    if (!a->cursor_shape_device) {
        a->cursor_shape_device = wp_cursor_shape_manager_v1_get_pointer(
            a->cursor_shape_manager, a->pointer);
        a->cursor_shape = 0;
    }

    uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    if (a->ui.pair_open) {
        if (a->ui.hover_pair_field)
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
        else if (a->ui.hover_pair_cancel || a->ui.hover_pair_confirm)
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
    } else if (a->ui.connect_open) {
        if (a->ui.hover_connect_field)
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
        else if (a->ui.hover_connect_cancel || a->ui.hover_connect_submit)
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
    } else if (a->ui.hover_toggle ||
        a->ui.hover_scan || a->ui.hover_pair || a->ui.hover_enable ||
        a->ui.hover_bt_discoverable || a->ui.hover_bt_adapter ||
        a->ui.hover_bt_adapter_card || a->ui.bt_picker_item >= 0 ||
        a->ui.hover_row >= 0 || a->ui.hover_nav >= 0) {
        shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
    } else if (a->pointer_x >= 0.0 && a->pointer_y >= 0.0 &&
               a->pointer_y < 96.0) {
        shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB;
    }

    if (shape != a->cursor_shape) {
        wp_cursor_shape_device_v1_set_shape(a->cursor_shape_device,
                                            a->pointer_serial, shape);
        a->cursor_shape = shape;
    }
}

static void connect_modal_close(App *a)
{
    Ui *u = &a->ui;
    if (!u->connect_open || u->connect_busy)
        return;

    u->connect_open = 0;
    u->connect_idx = -1;
    u->connect_secure = 0;
    u->connect_focus = 0;
    u->connect_msg[0] = 0;
    memset(u->connect_pass, 0, sizeof u->connect_pass);
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void connect_modal_open(App *a, int idx)
{
    Ui *u = &a->ui;
    if (u->connect_open || u->connect_busy || u->pair_open ||
        u->wifi_action_kind != WIFI_ACTION_NONE ||
        a->bt_op != NULL ||
        idx < 0 || idx >= u->net_count)
        return;

    WifiNet *n = &u->nets[idx];
    if (!n->ssid[0] || n->connected)
        return;

    bt_picker_close(a);
    u->connect_open = 1;
    u->connect_idx = idx;
    u->connect_secure = wifi_is_secure(n);
    snprintf(u->connect_ssid, sizeof u->connect_ssid, "%s", n->ssid);
    memcpy(u->connect_ssid_raw, n->ssid_raw, sizeof u->connect_ssid_raw);
    u->connect_ssid_len = n->ssid_len;
    snprintf(u->connect_security, sizeof u->connect_security,
             "%s", n->security);
    u->connect_pass[0] = 0;
    u->connect_msg[0] = 0;
    u->connect_busy = 0;
    u->connect_focus = 1;
    u->connect_caret_t = u->t;
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void switch_tab(App *a, int tab)
{
    if (a->ui.tab == tab)
        return;
    bt_picker_close(a);
    a->ui.tab = tab;
    a->ui.hover_row = -1;
    a->ui.list_scroll = 0.0;
    a->ui.list_scroll_target = 0.0;
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void toggle_active(App *a)
{
    if (a->ui.tab == TAB_WIFI) {
        set_wifi_radio(a, !a->ui.wifi_on);
    } else {
        set_bt_radio(a, !a->ui.bt_on);
    }
    a->resync_at = mono_sec() + 1.2;
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void pointer_enter(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface,
                          wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer; (void)serial; (void)surface;
    App *a = data;
    a->pointer_serial = serial;
    a->pointer_x = wl_fixed_to_double(sx);
    a->pointer_y = wl_fixed_to_double(sy);
    a->cursor_shape = 0;
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void pointer_leave(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface)
{
    (void)pointer; (void)serial; (void)surface;
    App *a = data;
    a->pointer_x = -1;
    a->pointer_y = -1;
    a->ui.hover_nav = -1;
    a->ui.hover_toggle = 0;
    a->ui.hover_scan = 0;
    a->ui.hover_pair = 0;
    a->ui.hover_enable = 0;
    a->ui.hover_bt_discoverable = 0;
    a->ui.hover_bt_adapter = 0;
    a->ui.hover_bt_adapter_card = 0;
    a->ui.bt_picker_item = -1;
    a->ui.hover_row = -1;
    a->ui.hover_row_action = 0;
    a->ui.hover_row_action_idx = -1;
    a->ui.hover_connect_field = 0;
    a->ui.hover_connect_cancel = 0;
    a->ui.hover_connect_submit = 0;
    a->ui.hover_pair_field = 0;
    a->ui.hover_pair_cancel = 0;
    a->ui.hover_pair_confirm = 0;
    a->ui.press_toggle = 0;
    update_cursor(a);
    mark_dirty(a);
}

static void pointer_motion(void *data, struct wl_pointer *pointer,
                           uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer; (void)time;
    App *a = data;
    a->pointer_x = wl_fixed_to_double(sx);
    a->pointer_y = wl_fixed_to_double(sy);
    if (update_hover(a))
        mark_dirty(a);
    update_cursor(a);
}

static void pointer_button(void *data, struct wl_pointer *pointer,
                           uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state)
{
    (void)pointer; (void)time;
    App *a = data;

    if (button != BTN_LEFT)
        return;

    mark_dirty(a);
    double x = a->pointer_x;
    double y = a->pointer_y;

    if (a->ui.pair_open) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            update_hover(a);
            update_cursor(a);
            if (hit_pair_field(a, x, y)) {
                a->ui.pair_caret_t = a->ui.t;
                mark_dirty(a);
            } else if (hit_pair_cancel(a, x, y)) {
                bt_agent_cancel(a);
            } else if (hit_pair_confirm(a, x, y)) {
                bt_agent_submit(a);
            }
            /* Do not treat a click outside the small popup as Cancel. While
             * pairing a keyboard it is easy to click the row behind it, and
             * that used to send Agent1.Canceled / AuthenticationCanceled.
             * Use CANCEL or Esc to deliberately reject the request. */
        }
        return;
    }

    if (a->ui.connect_open) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            update_hover(a);
            update_cursor(a);
            if (hit_connect_field(a, x, y)) {
                /* The password field is the only text target, so a click
                 * keeps focus there and restarts the caret blink. */
                a->ui.connect_focus = 1;
                a->ui.connect_caret_t = a->ui.t;
                mark_dirty(a);
            } else if (hit_connect_cancel(a, x, y)) {
                connect_modal_close(a);
            } else if (hit_connect_submit(a, x, y)) {
                start_wifi_connect(a);
            } else if (!hit_connect_card(x, y)) {
                connect_modal_close(a);
            }
        }
        return;
    }

    if (a->ui.bt_picker_open) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            update_hover(a);
            update_cursor(a);
            int item = hit_bt_picker_item(a, x, y);
            if (item >= 0)
                select_bt_adapter(a, item);
            else
                bt_picker_close(a);
        }
        return;
    }

    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        update_hover(a);
        update_cursor(a);
        int nav = hit_nav(x, y);
        int adapter_hit = hit_bt_adapter(a, x, y);
        int row = hit_row(a, x, y);
        int row_action = hit_row_action(&a->ui, row, x, y);
        if (adapter_hit) {
            bt_picker_show(a, adapter_hit == 2);
        } else if (hit_toggle(x, y)) {
            a->ui.press_toggle = 1;
        } else if (nav >= 0) {
            switch_tab(a, nav);
        } else if (hit_scan(a, x, y)) {
            if (a->ui.wifi_on)
                request_wifi_scan(a, 1);
        } else if (hit_pair(a, x, y)) {
            toggle_bt_discovery(a);
        } else if (hit_bt_discoverable(a, x, y)) {
            set_bt_discoverable(a, !a->ui.bt_discoverable);
        } else if (hit_enable(a, x, y)) {
            if (a->ui.tab == TAB_WIFI)
                set_wifi_radio(a, 1);
            else
                set_bt_radio(a, 1);
            a->resync_at = mono_sec() + 1.2;
        } else if (a->ui.tab == TAB_BLUETOOTH && row >= 0 &&
                   row_action != WIFI_ACTION_NONE) {
            start_bt_action(a, row_action, row);
        } else if (a->ui.tab == TAB_BLUETOOTH && row >= 0 &&
                   row < a->ui.bt_count) {
            BtDev *d = &a->ui.bt[row];
            if (!d->connected)
                start_bt_action(a, BT_ACTION_CONNECT, row);
        } else if (a->ui.tab == TAB_BLUETOOTH && row >= a->ui.bt_count &&
                   row < a->ui.bt_count + a->ui.bt_found_count) {
            /* Clicking a discovered row starts pairing, like its PAIR button. */
            start_bt_action(a, BT_ACTION_PAIR, row);
        } else if (a->ui.tab == TAB_WIFI && row >= 0 &&
                   row_action != WIFI_ACTION_NONE) {
            start_wifi_action(a, row_action, row);
        } else if (a->ui.tab == TAB_WIFI && row >= 0) {
            WifiNet *n = &a->ui.nets[row];
            if (n->saved && !n->connected)
                start_wifi_action(a, WIFI_ACTION_ACTIVATE, row);
            else if (!n->connected)
                connect_modal_open(a, row);
        } else if (y < 96.0) {
            if (a->toplevel && a->seat)
                xdg_toplevel_move(a->toplevel, a->seat, serial);
        }
    } else if (a->ui.press_toggle) {
        a->ui.press_toggle = 0;
        if (hit_toggle(x, y))
            toggle_active(a);
    }
}

static void pointer_axis(void *data, struct wl_pointer *pointer,
                         uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)pointer; (void)time;
    App *a = data;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL ||
        a->ui.connect_open || a->ui.pair_open || a->ui.bt_picker_open)
        return;

    double v = wl_fixed_to_double(value);
    /* Wheel notches arrive as ~10-15 or ~120; touchpads send small
     * fractional deltas.  Normalize both to rows before easing. */
    if (fabs(v) >= 100.0)
        v /= 120.0;
    else
        v /= 12.0;
    if (v == 0.0)
        return;
    list_scroll_by(&a->ui, v);
    update_hover(a);
    update_cursor(a);
    mark_dirty(a);
}

static void pointer_frame(void *data, struct wl_pointer *pointer)
{
    (void)data; (void)pointer;
}

static void pointer_axis_source(void *data, struct wl_pointer *pointer,
                                uint32_t source)
{
    (void)data; (void)pointer; (void)source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *pointer,
                              uint32_t time, uint32_t axis)
{
    (void)data; (void)pointer; (void)time; (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *pointer,
                                  uint32_t axis, int32_t discrete)
{
    (void)data; (void)pointer; (void)axis; (void)discrete;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
};

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard,
                            uint32_t format, int32_t fd, uint32_t size)
{
    (void)keyboard;
    App *a = data;

    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }

    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return;

    struct xkb_keymap *km = xkb_keymap_new_from_string(
        a->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km)
        return;

    struct xkb_state *st = xkb_state_new(km);
    if (!st) {
        xkb_keymap_unref(km);
        return;
    }

    xkb_state_unref(a->xkb_state);
    xkb_keymap_unref(a->xkb_keymap);
    a->xkb_keymap = km;
    a->xkb_state = st;
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard,
                           uint32_t serial, struct wl_surface *surface,
                           struct wl_array *keys)
{
    (void)keyboard; (void)serial; (void)surface; (void)keys;
    App *a = data;
    a->keyboard_focused = 1;
    a->ui.connect_caret_t = a->ui.t;
    mark_dirty(a);
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard,
                           uint32_t serial, struct wl_surface *surface)
{
    (void)keyboard; (void)serial; (void)surface;
    App *a = data;
    a->keyboard_focused = 0;
    mark_dirty(a);
}

static void connect_modal_key(App *a, uint32_t key)
{
    Ui *u = &a->ui;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(a->xkb_state, key + 8);

    if (u->connect_busy)
        return;
    if (sym == XKB_KEY_Escape) {
        connect_modal_close(a);
        return;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        start_wifi_connect(a);
        return;
    }
    if (!u->connect_secure)
        return;

    if (sym == XKB_KEY_BackSpace) {
        size_t len = strlen(u->connect_pass);
        if (len > 0) {
            size_t n = len - 1;
            while (n > 0 && ((unsigned char)u->connect_pass[n] & 0xC0) == 0x80)
                n--;
            u->connect_pass[n] = 0;
            u->connect_msg[0] = 0;
            u->connect_caret_t = u->t;
            mark_dirty(a);
        }
        return;
    }

    char buf[16];
    int n = xkb_state_key_get_utf8(a->xkb_state, key + 8, buf, sizeof buf);
    if (n <= 0)
        return;

    size_t len = strlen(u->connect_pass);
    size_t room = sizeof u->connect_pass - len - 1;
    if (room == 0)
        return;

    size_t add = 0;
    for (int i = 0; i < n; ) {
        unsigned char c = (unsigned char)buf[i];
        size_t clen = utf8_seq_len(c);
        if (clen == 0 || (size_t)(n - i) < clen) {
            i++;
            continue;
        }
        if (clen == 1 && (c < 0x20 || c == 0x7f)) {
            i++;
            continue;
        }
        /* Never store a truncated multibyte sequence near the buffer end. */
        if (add + clen > room)
            break;
        memcpy(u->connect_pass + len + add, buf + i, clen);
        add += clen;
        i += (int)clen;
    }
    if (add > 0) {
        u->connect_pass[len + add] = 0;
        u->connect_msg[0] = 0;
        u->connect_caret_t = u->t;
        mark_dirty(a);
    }
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard,
                         uint32_t serial, uint32_t time,
                         uint32_t key, uint32_t state)
{
    (void)keyboard; (void)serial; (void)time;
    App *a = data;

    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !a->xkb_state)
        return;

    if (a->ui.pair_open) {
        pair_modal_key(a, key);
        return;
    }
    if (a->ui.connect_open) {
        connect_modal_key(a, key);
        return;
    }
    if (a->ui.bt_picker_open) {
        bt_picker_key(a, key);
        return;
    }

    mark_dirty(a);
    xkb_keysym_t sym = xkb_state_key_get_one_sym(a->xkb_state, key + 8);
    if (sym == XKB_KEY_Escape || sym == XKB_KEY_q || sym == XKB_KEY_Q) {
        a->quit = 1;
    } else if (sym == XKB_KEY_Tab || sym == XKB_KEY_Left ||
               sym == XKB_KEY_Right || sym == XKB_KEY_h || sym == XKB_KEY_l) {
        switch_tab(a, a->ui.tab == TAB_WIFI ? TAB_BLUETOOTH : TAB_WIFI);
    } else if (sym == XKB_KEY_1) {
        switch_tab(a, TAB_WIFI);
    } else if (sym == XKB_KEY_2) {
        switch_tab(a, TAB_BLUETOOTH);
    } else if (sym == XKB_KEY_space || sym == XKB_KEY_Return ||
               sym == XKB_KEY_KP_Enter) {
        toggle_active(a);
    } else if (sym == XKB_KEY_s || sym == XKB_KEY_S) {
        if (a->ui.tab == TAB_WIFI) {
            if (a->ui.wifi_on)
                request_wifi_scan(a, 1);
        } else if (a->ui.bt_on) {
            toggle_bt_discovery(a);
        }
    }
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard,
                               uint32_t serial, uint32_t dep,
                               uint32_t latched, uint32_t locked,
                               uint32_t group)
{
    (void)keyboard; (void)serial;
    App *a = data;
    if (a->xkb_state)
        xkb_state_update_mask(a->xkb_state, dep, latched, locked, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard,
                                 int32_t rate, int32_t delay)
{
    (void)data; (void)keyboard; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    App *a = data;

    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->pointer) {
        a->pointer = wl_seat_get_pointer(seat);
        if (a->pointer)
            wl_pointer_add_listener(a->pointer, &pointer_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && a->pointer) {
        if (a->cursor_shape_device) {
            wp_cursor_shape_device_v1_destroy(a->cursor_shape_device);
            a->cursor_shape_device = NULL;
            a->cursor_shape = 0;
        }
        wl_pointer_destroy(a->pointer);
        a->pointer = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !a->keyboard) {
        a->keyboard = wl_seat_get_keyboard(seat);
        if (a->keyboard)
            wl_keyboard_add_listener(a->keyboard, &keyboard_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && a->keyboard) {
        wl_keyboard_destroy(a->keyboard);
        a->keyboard = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void release_seat(App *a)
{
    if (a->cursor_shape_device) {
        wp_cursor_shape_device_v1_destroy(a->cursor_shape_device);
        a->cursor_shape_device = NULL;
        a->cursor_shape = 0;
    }
    if (a->pointer) {
        wl_pointer_destroy(a->pointer);
        a->pointer = NULL;
    }
    if (a->keyboard) {
        wl_keyboard_destroy(a->keyboard);
        a->keyboard = NULL;
    }
    a->keyboard_focused = 0;
    if (a->seat) {
        wl_seat_destroy(a->seat);
        a->seat = NULL;
    }
    a->seat_global = 0;
}

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface,
                            uint32_t version)
{
    App *a = data;

    if (!strcmp(interface, wl_compositor_interface.name)) {
        if (!a->compositor)
            a->compositor = wl_registry_bind(registry, name,
                                             &wl_compositor_interface,
                                             version < 4 ? version : 4);
    } else if (!strcmp(interface, wl_shm_interface.name)) {
        if (!a->shm) {
            a->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
            if (a->shm)
                wl_shm_add_listener(a->shm, &shm_listener, a);
        }
    } else if (!strcmp(interface, xdg_wm_base_interface.name)) {
        if (!a->wm_base) {
            a->wm_base = wl_registry_bind(registry, name,
                                          &xdg_wm_base_interface, 1);
            if (a->wm_base)
                xdg_wm_base_add_listener(a->wm_base, &wm_base_listener, a);
        }
    } else if (!strcmp(interface,
                       zxdg_decoration_manager_v1_interface.name)) {
        if (!a->deco_manager)
            a->deco_manager = wl_registry_bind(
                registry, name, &zxdg_decoration_manager_v1_interface, 1);
    } else if (!strcmp(interface,
                       xdg_toplevel_icon_manager_v1_interface.name)) {
        if (!a->icon_manager)
            a->icon_manager = wl_registry_bind(
                registry, name, &xdg_toplevel_icon_manager_v1_interface, 1);
    } else if (!strcmp(interface,
                       wp_cursor_shape_manager_v1_interface.name)) {
        if (!a->cursor_shape_manager)
            a->cursor_shape_manager = wl_registry_bind(
                registry, name, &wp_cursor_shape_manager_v1_interface, 1);
    } else if (!strcmp(interface, wl_seat_interface.name)) {
        /* One seat is tracked; binding every seat into a->seat would make
         * them fight over the same pointer/keyboard. */
        if (a->seat)
            return;
        a->seat = wl_registry_bind(registry, name, &wl_seat_interface,
                                   version < 5 ? version : 5);
        if (a->seat) {
            a->seat_global = name;
            wl_seat_add_listener(a->seat, &seat_listener, a);
        }
    } else if (!strcmp(interface, wl_output_interface.name)) {
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            Output *o = &a->outputs[i];
            if (o->output)
                continue;
            o->output = wl_registry_bind(registry, name,
                                         &wl_output_interface,
                                         version < 2 ? version : 2);
            if (!o->output)
                return;
            o->global_name = name;
            o->scale = 1;
            o->entered = 0;
            o->app = a;
            wl_output_add_listener(o->output, &output_listener, o);
            break;
        }
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name)
{
    (void)registry;
    App *a = data;
    if (a->seat && name == a->seat_global)
        release_seat(a);
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        Output *o = &a->outputs[i];
        if (!o->output || o->global_name != name)
            continue;
        wl_output_destroy(o->output);
        o->output = NULL;
        o->entered = 0;
        /* Drop this output's scale now; a compositor may never send
         * surface.leave after the output is gone. */
        recalc_scale(a);
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static int wayland_start(App *a)
{
    a->display = wl_display_connect(NULL);
    if (!a->display) {
        fprintf(stderr, "jtnetworks: cannot connect to a Wayland display\n");
        return 0;
    }

    a->registry = wl_display_get_registry(a->display);
    wl_registry_add_listener(a->registry, &registry_listener, a);
    if (wl_display_roundtrip(a->display) < 0 ||
        wl_display_roundtrip(a->display) < 0) {
        fprintf(stderr, "jtnetworks: Wayland roundtrip failed\n");
        return 0;
    }

    if (!a->compositor || !a->shm || !a->wm_base) {
        fprintf(stderr, "jtnetworks: missing wl_compositor, wl_shm "
                        "or xdg_wm_base\n");
        return 0;
    }
    if (!a->has_argb) {
        fprintf(stderr, "jtnetworks: compositor has no ARGB8888 shm format\n");
        return 0;
    }

    a->surface = wl_compositor_create_surface(a->compositor);
    if (!a->surface) {
        fprintf(stderr, "jtnetworks: cannot create wl_surface\n");
        return 0;
    }
    wl_surface_add_listener(a->surface, &surface_listener, a);

    if (wl_surface_get_version(a->surface) < 3) {
        a->scale = 1;
        a->fixed_scale = 1;
    }

    a->xdg_surface = xdg_wm_base_get_xdg_surface(a->wm_base, a->surface);
    if (!a->xdg_surface) return 0;
    xdg_surface_add_listener(a->xdg_surface, &xdg_surface_listener, a);
    a->toplevel = xdg_surface_get_toplevel(a->xdg_surface);
    if (!a->toplevel) return 0;
    xdg_toplevel_add_listener(a->toplevel, &toplevel_listener, a);
    xdg_toplevel_set_title(a->toplevel, "JTLab Networks");
    xdg_toplevel_set_app_id(a->toplevel, "jtnetworks");
    xdg_toplevel_set_min_size(a->toplevel, (int)WIN_W_DESIGN,
                              (int)WIN_H_DESIGN);

    if (a->state_w > 0 && a->state_h > 0) {
        if (a->state_w < (int)WIN_W_DESIGN)
            a->state_w = (int)WIN_W_DESIGN;
        if (a->state_h < (int)WIN_H_DESIGN)
            a->state_h = (int)WIN_H_DESIGN;
        WIN_W = a->state_w;
        WIN_H = a->state_h;
    }
    xdg_surface_set_window_geometry(a->xdg_surface, 0, 0,
                                    (int)WIN_W, (int)WIN_H);
    if (a->state_maximized)
        xdg_toplevel_set_maximized(a->toplevel);

    if (a->deco_manager) {
        a->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
            a->deco_manager, a->toplevel);
        if (a->decoration) {
            zxdg_toplevel_decoration_v1_add_listener(
                a->decoration, &decoration_listener, a);
            zxdg_toplevel_decoration_v1_set_mode(
                a->decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
    }

    if (a->icon_manager) {
        struct xdg_toplevel_icon_v1 *icon =
            xdg_toplevel_icon_manager_v1_create_icon(a->icon_manager);
        if (icon) {
            xdg_toplevel_icon_v1_set_name(icon, "jtnetworks");
            xdg_toplevel_icon_manager_v1_set_icon(a->icon_manager,
                                                  a->toplevel, icon);
            xdg_toplevel_icon_v1_destroy(icon);
        }
    }

    if (wl_surface_get_version(a->surface) >= 3)
        wl_surface_set_buffer_scale(a->surface, a->scale);
    wl_surface_commit(a->surface);
    return 1;
}

/* ------------------------------------------------------------------ */
/*  Live control socket                                                */
/* ------------------------------------------------------------------ */

static void
ctl_path(char *buf, size_t n)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) rt = "/tmp";
    snprintf(buf, n, "%s/jtnetworks-ctl.sock", rt);
}

static void
ctl_handle_line(App *a, char *line)
{
    while (*line == ' ' || *line == '\t')
        line++;

    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\t' ||
                     line[n - 1] == '\r' || line[n - 1] == '\n'))
        line[--n] = '\0';

    if (!strcmp(line, "quit")) {
        a->quit = 1;
        return;
    }

    if (!strcmp(line, "fonts")) {
        char old[sizeof(g_font_family)];
        snprintf(old, sizeof old, "%s", g_font_family);
        if (fonts_config_load() && strcmp(old, g_font_family) != 0) {
            font_cache_clear();
            mark_dirty(a);
        }
        return;
    }

    if (!strncmp(line, "rainbow", 7) &&
        (line[7] == '\0' || line[7] == ' ' || line[7] == '\t')) {
        const char *arg = line + 7;
        while (*arg == ' ' || *arg == '\t')
            arg++;
        int on;
        if (!*arg || !strcmp(arg, "toggle"))
            on = !rainbow_mode;
        else if (!strcmp(arg, "on"))
            on = 1;
        else if (!strcmp(arg, "off"))
            on = 0;
        else
            return;
        rainbow_set(on, mono_sec());
        mark_dirty(a);
        return;
    }

    if (strncmp(line, "accent", 6) == 0 &&
        (line[6] == ' ' || line[6] == '\t')) {
        const char *arg = line + 6;
        while (*arg == ' ' || *arg == '\t')
            arg++;
        unsigned rgb;
        if (accent_parse(arg, &rgb)) {
            accent_set(rgb);
            mark_dirty(a);
        }
    }
}

static void
ctl_close_client(App *a)
{
    if (a->ctl_client_fd >= 0) {
        close(a->ctl_client_fd);
        a->ctl_client_fd = -1;
    }
    a->ctl_len = 0;
}

static void
ctl_process(App *a, int flush)
{
    size_t start = 0;
    for (size_t i = 0; i < a->ctl_len; i++) {
        if (a->ctl_buf[i] == '\n') {
            a->ctl_buf[i] = '\0';
            ctl_handle_line(a, a->ctl_buf + start);
            start = i + 1;
        }
    }
    if (start > 0) {
        memmove(a->ctl_buf, a->ctl_buf + start, a->ctl_len - start);
        a->ctl_len -= start;
    }
    if (flush && a->ctl_len > 0) {
        a->ctl_buf[a->ctl_len] = '\0';
        ctl_handle_line(a, a->ctl_buf);
        a->ctl_len = 0;
    }
}

static void
ctl_read_client(App *a)
{
    char buf[128];
    /* Bound the work per event-loop turn: a peer streaming newlines must not
     * starve Wayland events.  The fd is non-blocking; leftovers are handled
     * on the next poll iteration. */
    for (int budget = 32; budget > 0; budget--) {
        ssize_t n = read(a->ctl_client_fd, buf, sizeof(buf));
        if (n > 0) {
            /* Process each chunk incrementally: a read can complete one line
             * and free space for the rest of the same read. */
            size_t off = 0;
            while (off < (size_t)n) {
                size_t room = sizeof(a->ctl_buf) - 1 - a->ctl_len;
                if (room == 0) {
                    ctl_close_client(a);
                    return;
                }
                size_t add = room < (size_t)n - off ? room : (size_t)n - off;
                memcpy(a->ctl_buf + a->ctl_len, buf + off, add);
                a->ctl_len += add;
                off += add;
                ctl_process(a, 0);
            }
            continue;
        }
        if (n == 0) {
            ctl_process(a, 1);
            ctl_close_client(a);
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            ctl_process(a, 1);
            ctl_close_client(a);
            return;
        }
        return;
    }
}

static void
ctl_accept(App *a)
{
    /* Cap accepts per turn so a connection flood cannot spin here forever. */
    for (int budget = 8; budget > 0; budget--) {
        int fd = accept4(a->ctl_fd, NULL, NULL,
                         SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (a->ctl_client_fd >= 0) {
            close(fd);
            continue;
        }
        a->ctl_client_fd = fd;
        a->ctl_len = 0;
    }
}

static int
ctl_start(App *a)
{
    char path[256];
    ctl_path(path, sizeof(path));

    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "jtnetworks: control socket path too long: %s\n",
                path);
        return 0;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        perror("jtnetworks: control socket");
        return 0;
    }
    /* A Unix socket's mode is fixed at bind() from the umask.  Without this
     * the /tmp fallback leaves a world-connectable control socket. */
    mode_t old_umask = umask(0077);
    int bound = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    umask(old_umask);
    if (bound < 0) {
        fprintf(stderr, "jtnetworks: cannot bind %s: %s\n",
                path, strerror(errno));
        close(fd);
        return 0;
    }
    if (listen(fd, 4) < 0) {
        fprintf(stderr, "jtnetworks: cannot listen on %s: %s\n",
                path, strerror(errno));
        close(fd);
        unlink(path);
        return 0;
    }

    a->ctl_fd = fd;
    return 1;
}

static void
ctl_cleanup(App *a)
{
    ctl_close_client(a);
    if (a->ctl_fd >= 0) {
        close(a->ctl_fd);
        a->ctl_fd = -1;
        char path[256];
        ctl_path(path, sizeof(path));
        unlink(path);
    }
}

/* Returns < 0 on a fatal display error, 0 otherwise. */
static int pump_events(App *a, int timeout_ms)
{
    GMainContext *def_ctx = g_main_context_default();
    GMainContext *nm_ctx = a->nm ? nm_client_get_main_context(a->nm) : NULL;

    for (;;) {
        int did = 0;
        while (g_main_context_pending(def_ctx)) {
            g_main_context_iteration(def_ctx, FALSE);
            did = 1;
        }
        if (nm_ctx && nm_ctx != def_ctx) {
            while (g_main_context_pending(nm_ctx)) {
                g_main_context_iteration(nm_ctx, FALSE);
                did = 1;
            }
        }
        if (!did)
            break;
    }

    if (wl_display_dispatch_pending(a->display) < 0)
        return -1;

    int want_write = 0;
    if (wl_display_flush(a->display) < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return -1;
        want_write = 1;
    }
    if (a->dirty && timeout_ms > 16)
        timeout_ms = 16;
    if (a->net_pending > 0 && timeout_ms > 16)
        timeout_ms = 16;
    if (a->bt_pending > 0 && timeout_ms > 16)
        timeout_ms = 16;

    struct pollfd pfd[3];
    pfd[0].fd = wl_display_get_fd(a->display);
    pfd[0].events = POLLIN | (want_write ? POLLOUT : 0);
    pfd[0].revents = 0;

    int nfds = 1;

    int ctl_idx = -1;
    int ctl_client_idx = -1;
    if (a->ctl_fd >= 0) {
        ctl_idx = nfds;
        pfd[nfds].fd = a->ctl_fd;
        pfd[nfds].events = POLLIN;
        pfd[nfds].revents = 0;
        nfds++;
    }
    if (a->ctl_client_fd >= 0) {
        ctl_client_idx = nfds;
        pfd[nfds].fd = a->ctl_client_fd;
        pfd[nfds].events = POLLIN;
        pfd[nfds].revents = 0;
        nfds++;
    }

    int pr = poll(pfd, (nfds_t)nfds, timeout_ms);
    if (pr < 0)
        return (errno == EINTR) ? 0 : -1;
    if (pr == 0)
        return 0;

    if (pfd[0].revents & POLLOUT) {
        if (wl_display_flush(a->display) < 0 && errno != EAGAIN)
            return -1;
    }
    if (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL))
        return -1;
    if (pfd[0].revents & POLLIN) {
        if (wl_display_dispatch(a->display) < 0)
            return -1;
    }

    if (ctl_idx >= 0 && (pfd[ctl_idx].revents & POLLIN))
        ctl_accept(a);
    if (ctl_client_idx >= 0 && pfd[ctl_client_idx].revents)
        ctl_read_client(a);
    return 0;
}

static void on_signal(int sig)
{
    (void)sig;
    g_signal_quit = 1;
}

static void app_cleanup(App *a)
{
    ctl_cleanup(a);
    stop_bt_discovery_sync(a);
    bt_agent_unregister(a);
    /* Detach independent BlueZ ops before cancelling so any late callback
     * frees its own op without touching the dying App. */
    bt_async_detach_all(a);
    bt_cancel_op(a);
    if (a->frame_cb) {
        wl_callback_destroy(a->frame_cb);
        a->frame_cb = NULL;
    }
    if (a->net_cancel) {
        g_cancellable_cancel(a->net_cancel);
        g_clear_object(&a->net_cancel);
    }
    if (a->nm_wifi_devs) {
        /* The device handlers carry the stack App as user_data, so they must
         * be disconnected before the App (and the client) go away. */
        for (guint i = 0; i < a->nm_wifi_devs->len; i++) {
            gpointer dev = g_ptr_array_index(a->nm_wifi_devs, i);
            g_signal_handlers_disconnect_by_data(dev, a);
        }
        g_ptr_array_unref(a->nm_wifi_devs);
        a->nm_wifi_devs = NULL;
    }
    if (a->nm) {
        g_signal_handlers_disconnect_by_data(a->nm, a);
        g_clear_object(&a->nm);
    }
    if (a->bt_bus) {
        if (a->bt_prop_sig)
            g_dbus_connection_signal_unsubscribe(a->bt_bus, a->bt_prop_sig);
        if (a->bt_om_sig)
            g_dbus_connection_signal_unsubscribe(a->bt_bus, a->bt_om_sig);
        if (a->bt_name_sig)
            g_dbus_connection_signal_unsubscribe(a->bt_bus, a->bt_name_sig);
    }
    /* Dispatch cancellations so orphaned Bluetooth ops free themselves. */
    for (int i = 0; i < 32 && g_main_context_pending(NULL); i++)
        g_main_context_iteration(NULL, FALSE);
    g_clear_object(&a->bt_bus);
    if (a->bt_cancel) {
        g_cancellable_cancel(a->bt_cancel);
        g_clear_object(&a->bt_cancel);
    }
    if (a->base) {
        cairo_surface_destroy(a->base);
        a->base = NULL;
        a->base_valid = 0;
    }
    release_seat(a);
    if (a->cursor_shape_manager)
        wp_cursor_shape_manager_v1_destroy(a->cursor_shape_manager);
    if (a->decoration)
        zxdg_toplevel_decoration_v1_destroy(a->decoration);
    if (a->toplevel)
        xdg_toplevel_destroy(a->toplevel);
    if (a->xdg_surface)
        xdg_surface_destroy(a->xdg_surface);
    if (a->surface)
        wl_surface_destroy(a->surface);
    if (a->deco_manager)
        zxdg_decoration_manager_v1_destroy(a->deco_manager);
    if (a->icon_manager)
        xdg_toplevel_icon_manager_v1_destroy(a->icon_manager);
    if (a->wm_base)
        xdg_wm_base_destroy(a->wm_base);
    if (a->shm)
        wl_shm_destroy(a->shm);
    if (a->compositor)
        wl_compositor_destroy(a->compositor);

    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (a->outputs[i].output) {
            wl_output_destroy(a->outputs[i].output);
            a->outputs[i].output = NULL;
        }
    }
    if (a->registry)
        wl_registry_destroy(a->registry);

    if (a->xkb_state)
        xkb_state_unref(a->xkb_state);
    if (a->xkb_keymap)
        xkb_keymap_unref(a->xkb_keymap);
    if (a->xkb_ctx)
        xkb_context_unref(a->xkb_ctx);

    if (a->display) {
        for (int i = 0; i < NBUFS; i++) {
            ShmBuf *b = &a->bufs[i];
            if (b->buffer && !b->busy) {
                wl_buffer_destroy(b->buffer);
                b->buffer = NULL;
            }
        }
        wl_display_flush(a->display);
        wl_display_disconnect(a->display);
        a->display = NULL;
    }

    for (int i = 0; i < NBUFS; i++) {
        ShmBuf *b = &a->bufs[i];
        if (b->data) {
            munmap(b->data, b->size);
            b->data = NULL;
        }
    }
}

/* ------------------------------------------------------------------ */
/*  Main loop                                                          */
/* ------------------------------------------------------------------ */

static void ui_step(Ui *u, double dt)
{
    u->wifi_k = approach(u->wifi_k, u->wifi_on ? 1.0 : 0.0, dt, 14.0);
    u->bt_k = approach(u->bt_k, u->bt_on ? 1.0 : 0.0, dt, 14.0);
    u->tab_mix = approach(u->tab_mix,
                          u->tab == TAB_BLUETOOTH ? 1.0 : 0.0, dt, 16.0);
    u->wifi_k = clampd(u->wifi_k, 0.0, 1.0);
    u->bt_k = clampd(u->bt_k, 0.0, 1.0);
    u->tab_mix = clampd(u->tab_mix, 0.0, 1.0);
    if (fabs(u->wifi_k - (u->wifi_on ? 1.0 : 0.0)) < 0.001)
        u->wifi_k = u->wifi_on ? 1.0 : 0.0;
    if (fabs(u->bt_k - (u->bt_on ? 1.0 : 0.0)) < 0.001)
        u->bt_k = u->bt_on ? 1.0 : 0.0;
    if (fabs(u->tab_mix - (u->tab == TAB_BLUETOOTH ? 1.0 : 0.0)) < 0.001)
        u->tab_mix = u->tab == TAB_BLUETOOTH ? 1.0 : 0.0;

    double maxs = list_max_scroll(u);
    u->list_scroll_target = clampd(u->list_scroll_target, 0.0, maxs);
    u->list_scroll = clampd(
        approach(u->list_scroll, u->list_scroll_target, dt, 16.0),
        0.0, maxs);
    if (fabs(u->list_scroll_target - u->list_scroll) < 0.1)
        u->list_scroll = u->list_scroll_target;
}

int main(int argc, char **argv)
{
    /* Must run before any cairo/Pango font lookup so glyphs are not
     * antialiased even when the host fontconfig enables it globally. */
    disable_font_antialiasing();
    (void)fonts_config_load();

    if (!accent_cli(&argc, argv))
        return 2;

    if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        printf("usage: %s [ACCENT] [rainbow]\n\n"
               "  ACCENT              #RRGGBB or RRGGBB, for example '#748382'\n"
               "  --accent COLOR      explicit form of ACCENT\n"
               "  rainbow             cycle accent colours (or --rainbow)\n\n"
               "the default accent is #E8A03C (amber)\n\n"
               "controls: Tab/1/2 switch, Space/Enter toggle, S scan, Esc/q quit\n"
               "          click a Wi-Fi row to connect; type password, Enter connects\n"
               "          saved rows: click to activate, buttons disconnect/forget\n"
               "          Bluetooth rows: connect, disconnect, forget\n"
               "live accent: jtnetworksctl accent '#RRGGBB'\n"
                "             jtnetworksctl rainbow [on|off|toggle]\n"
               "live font:   jtnetworksctl fonts\n"
               "requires a Wayland compositor supporting xdg-shell\n", argv[0]);
        return 0;
    }

    App a;
    memset(&a, 0, sizeof a);
    a.scale = 1;
    a.ctl_fd = -1;
    a.ctl_client_fd = -1;
    state_load(&a);
    a.net_cancel = g_cancellable_new();
    a.bt_cancel = g_cancellable_new();
    a.ui.tab = TAB_WIFI;
    a.ui.wifi_on = 1;
    a.ui.bt_on = 1;
    a.ui.wifi_k = 1.0;
    a.ui.bt_k = 1.0;
    a.ui.tab_mix = 0.0;
    a.ui.deco_t = 2.35;
    a.ui.hover_nav = -1;
    a.ui.hover_row = -1;
    a.ui.hover_row_action_idx = -1;
    a.ui.wifi_action_row = -1;
    a.ui.bt_action_row = -1;
    a.ui.allow_mutation = 1;
    a.ui.connect_idx = -1;
    a.ui.wifi_scan_anim_until = -10.0;

    const char *scale_env = getenv("JTNETWORKS_SCALE");
    if (scale_env && *scale_env) {
        int s = (int)lround(atof(scale_env));
        if (s < 1) s = 1;
        if (s > 3) s = 3;
        a.scale = s;
        a.fixed_scale = 1;
    }

    a.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!a.xkb_ctx) {
        fprintf(stderr, "jtnetworks: cannot create xkb context\n");
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    GError *nm_err = NULL;
    a.nm = nm_client_new(NULL, &nm_err);
    if (!a.nm) {
        fprintf(stderr, "jtnetworks: NetworkManager unavailable: %s\n",
                nm_err ? nm_err->message : "unknown error");
        g_clear_error(&nm_err);
    } else {
        g_signal_connect(a.nm, "notify::wireless-enabled",
                         G_CALLBACK(nm_prop_cb), &a);
        g_signal_connect(a.nm, "notify::active-connections",
                         G_CALLBACK(nm_prop_cb), &a);
        g_signal_connect(a.nm, "notify::devices",
                         G_CALLBACK(nm_prop_cb), &a);
        g_signal_connect(a.nm, "connection-added",
                         G_CALLBACK(nm_changed_cb), &a);
        g_signal_connect(a.nm, "connection-removed",
                         G_CALLBACK(nm_changed_cb), &a);
        g_signal_connect(a.nm, "device-added",
                         G_CALLBACK(nm_device_added_cb), &a);
        g_signal_connect(a.nm, "device-removed",
                         G_CALLBACK(nm_changed_cb), &a);
        g_signal_connect(a.nm, "active-connection-added",
                         G_CALLBACK(nm_changed_cb), &a);
        g_signal_connect(a.nm, "active-connection-removed",
                         G_CALLBACK(nm_changed_cb), &a);
        nm_wifi_device_watch(&a, wifi_device(a.nm));
    }

    GError *bt_err = NULL;
    a.bt_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &bt_err);
    if (!a.bt_bus) {
        fprintf(stderr, "jtnetworks: BlueZ D-Bus unavailable: %s\n",
                bt_err ? bt_err->message : "unknown error");
        g_clear_error(&bt_err);
    } else {
        a.bt_prop_sig = g_dbus_connection_signal_subscribe(
            a.bt_bus, BLUEZ_SERVICE, BLUEZ_PROPERTIES_IFACE,
            "PropertiesChanged", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
            bt_signal_cb, &a, NULL);
        a.bt_om_sig = g_dbus_connection_signal_subscribe(
            a.bt_bus, BLUEZ_SERVICE, BLUEZ_OBJECT_MANAGER_IFACE,
            NULL, BLUEZ_ROOT_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
            bt_signal_cb, &a, NULL);
        a.bt_name_sig = g_dbus_connection_signal_subscribe(
            a.bt_bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
            "NameOwnerChanged", "/org/freedesktop/DBus", BLUEZ_SERVICE,
            G_DBUS_SIGNAL_FLAGS_NONE, bt_signal_cb, &a, NULL);
        bt_agent_register(&a);
    }

    sys_refresh(&a.ui, a.nm, a.bt_bus, a.bt_cancel);
    a.ui.wifi_k = a.ui.wifi_on ? 1.0 : 0.0;
    a.ui.bt_k = a.ui.bt_on ? 1.0 : 0.0;
    request_wifi_scan(&a, 0);

    if (!wayland_start(&a)) {
        app_cleanup(&a);
        return 1;
    }

    ctl_start(&a);

    a.t0 = mono_sec();
    a.last_anim_step = a.t0;
    a.last_draw = 0.0;
    if (a.bt_auto_count > 0 || !a.bt_auto_migrated)
        a.bt_auto_at = a.t0 + 2.0;
    mark_dirty(&a);
    int prev_animating = 0;

    while (!a.quit && !g_signal_quit) {
        double now = mono_sec();

        if (a.ui.wifi_msg[0] && a.ui.t - a.ui.wifi_msg_t >= 4.0) {
            a.ui.wifi_msg[0] = 0;
            mark_dirty(&a);
        }
        if (a.ui.bt_msg[0] && a.ui.t - a.ui.bt_msg_t >= 4.0) {
            a.ui.bt_msg[0] = 0;
            mark_dirty(&a);
        }

        /* A nearby device's friendly Name frequently arrives after the
         * object first appears.  Poll BlueZ while scanning so rows pick up
         * late name changes even if a PropertiesChanged signal is missed. */
        if (a.ui.bt_discovering && a.bt_poll_at > 0.0 && now >= a.bt_poll_at) {
            read_bt(&a.ui, a.bt_bus, a.bt_cancel);
            a.bt_poll_at = now + 2.0;
            mark_dirty(&a);
        }

        /* Coalesced BlueZ signal refresh: one state read for a whole burst
         * of device/adapter property changes. */
        if (a.bt_refresh_at > 0.0 && now >= a.bt_refresh_at) {
            a.bt_refresh_at = 0.0;
            read_bt(&a.ui, a.bt_bus, a.bt_cancel);
            update_hover(&a);
            update_cursor(&a);
            mark_dirty(&a);
        }

        if (a.resync_at > 0.0 && now >= a.resync_at) {
            sys_refresh(&a.ui, a.nm, a.bt_bus, a.bt_cancel);
            update_hover(&a);
            update_cursor(&a);
            if (a.ui.wifi_on)
                request_wifi_scan(&a, 0);
            a.resync_at = 0.0;
            mark_dirty(&a);
        }

        if (a.bt_auto_at > 0.0 && now >= a.bt_auto_at)
            bt_auto_run(&a, !a.bt_auto_migrated);

        int k_animating =
            fabs(a.ui.wifi_k - (a.ui.wifi_on ? 1.0 : 0.0)) > 0.003 ||
            fabs(a.ui.bt_k - (a.ui.bt_on ? 1.0 : 0.0)) > 0.003;
        int tab_animating =
            fabs(a.ui.tab_mix -
                 (a.ui.tab == TAB_BLUETOOTH ? 1.0 : 0.0)) > 0.003;
        int spinner_animating = a.ui.wifi_scanning ||
            a.ui.t < a.ui.wifi_scan_anim_until;
        int caret_animating =
            (a.ui.connect_open && a.ui.connect_focus &&
             a.ui.connect_secure && !a.ui.connect_busy &&
             a.keyboard_focused) ||
            (a.ui.pair_open && pair_wants_entry(a.ui.pair_kind) &&
             a.keyboard_focused);
        int scroll_animating =
            fabs(a.ui.list_scroll_target - a.ui.list_scroll) > 0.1;
        if (scroll_animating) {
            update_hover(&a);
            update_cursor(&a);
        }
        int animating = k_animating || tab_animating ||
                        spinner_animating || scroll_animating || rainbow_mode;
        /* The list is redrawn over the base every paint (paint_list_overlay),
         * so scrolling can keep using it; only animations that move cached
         * chrome (toggle knob, tab crossfade) force a full repaint. */
        int use_cache = !(k_animating || tab_animating);

        if (prev_animating && !animating)
            mark_dirty(&a);
        prev_animating = animating;

        /* Ambient decoration and eased values are advanced in frame_done(),
         * on the compositor's frame clock.  Rainbow cycling and tab
         * crossfades run at TAB_FPS; other transitions and idle ambient
         * motion are slower. */
        double interval;
        if (rainbow_mode || scroll_animating || tab_animating)
            interval = 1.0 / TAB_FPS;
        else if (k_animating || caret_animating)
            interval = 1.0 / 30.0;
        else if (spinner_animating)
            interval = 1.0 / 15.0;
        else
            interval = 1.0 / AMBIENT_FPS;

        int ambient = a.configured && !a.ui.connect_open && !a.ui.pair_open;
        int need_draw = a.dirty || animating || ambient || caret_animating;
        int due = a.dirty || a.last_draw == 0.0 ||
                  now - a.last_draw >= interval;
        int draw_failed = 0;
        if (need_draw && due && !a.frame_cb) {
            if (app_draw(&a, use_cache)) {
                a.dirty = 0;
                a.last_draw = now;
            } else {
                draw_failed = 1;
            }
        }

        /* Pending frame callbacks wake us at the next refresh, so resizes
         * repaint immediately.  With no callback outstanding we sleep until
         * the next ambient animation frame. */
        int timeout = 200;
        if (!a.configured) {
            timeout = 100;
        } else if (a.frame_cb) {
            timeout = 100;
        } else if (need_draw) {
            double wait = interval - (mono_sec() - a.last_draw);
            if (wait < 0.0) wait = 0.0;
            timeout = (int)(wait * 1000.0) + 1;
            /* A failed draw (all SHM buffers busy) must not spin at 1 ms;
             * wl_buffer.release wakes poll() when a buffer frees up. */
            if (draw_failed && timeout < 16)
                timeout = 16;
        }
        if (a.resync_at > 0.0) {
            double wait = a.resync_at - mono_sec();
            if (wait < 0.0) wait = 0.0;
            int rt = (int)(wait * 1000.0) + 1;
            if (rt < timeout) timeout = rt;
        }
        if (a.bt_refresh_at > 0.0) {
            double wait = a.bt_refresh_at - mono_sec();
            if (wait < 0.0) wait = 0.0;
            int rt = (int)(wait * 1000.0) + 1;
            if (rt < timeout) timeout = rt;
        }
        if (a.bt_auto_at > 0.0) {
            double wait = a.bt_auto_at - mono_sec();
            if (wait < 0.0) wait = 0.0;
            int rt = (int)(wait * 1000.0) + 1;
            if (rt < timeout) timeout = rt;
        }

        if (pump_events(&a, timeout) < 0)
            break;
    }

    if (a.configured)
        state_save(&a);
    app_cleanup(&a);
    return 0;
}

