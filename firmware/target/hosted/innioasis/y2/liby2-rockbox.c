/*
 * Innioasis Y2 (Reborn / Y2Linux) Hardware Abstraction Layer for Rockbox
 * Implements the liby1.h interface natively on Y2Linux:
 *   - Display:   /dev/fb0 (DRM fbdev emulation, 480x360, RGB565 or XRGB8888)
 *   - Backlight: /sys/class/backlight/y2-backlight
 *   - Power/Bat: /sys/class/power_supply/BAT0 & y2-usb-presence
 *   - Bluetooth: /usr/sbin/y2-platform & y2-radiod / BlueALSA (NO Wi-Fi)
 *   - Storage:   /media/sd (microSD) & /media/internal (Y2MEDIA)
 */
#define RB_FILESYSTEM_OS
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <unistd.h>

#include "liby1.h"

extern void y2_pcm_set_bt_device(const char *mac);

/* ── Core / Sysfs / Logging ──────────────────────────────────────────────── */

static bool g_log_enabled = false;
static int g_log_fd = -1;

static void y2_ensure_log_fd(void)
{
    if (g_log_fd >= 0)
        return;
    /* /media/internal/music is Internal Storage root over USB MTP; /media/sd is often read-only */
    g_log_fd = open("/media/internal/music/rockbox_y2.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (g_log_fd < 0)
        g_log_fd = open("/media/sd/rockbox_y2.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (g_log_fd < 0)
        g_log_fd = open("/media/internal/rockbox_y2.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (g_log_fd < 0)
        g_log_fd = open("/tmp/rockbox_y2.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
}

static void y2_crash_handler(int sig)
{
    y2_ensure_log_fd();
    char buf[96];
    int n = snprintf(buf, sizeof(buf), "\n=== ROCKBOX Y2 CRASH: signal %d ===\n", sig);
    if (g_log_fd >= 0 && n > 0) {
        (void)write(g_log_fd, buf, (size_t)n);
        void *bt[32];
        int frames = backtrace(bt, 32);
        backtrace_symbols_fd(bt, frames, g_log_fd);
        fsync(g_log_fd);
    }
    _exit(128 + sig);
}

__attribute__((constructor))
static void y2_early_log_init(void)
{
    /* Y2Linux keeps /media/sd mounted read-only between writes; remount rw
     * before main() so Rockbox can persist config.cfg, skins, and resolution. */
    if (mount(NULL, "/media/sd", NULL, MS_REMOUNT, NULL) != 0)
        (void)system("mount -o remount,rw /media/sd >/dev/null 2>&1");

    signal(SIGSEGV, y2_crash_handler);
    signal(SIGABRT, y2_crash_handler);
    signal(SIGBUS,  y2_crash_handler);
    signal(SIGILL,  y2_crash_handler);
    signal(SIGFPE,  y2_crash_handler);
}

int y1_init(void)
{
    y1_log("[y2] y1_init()\n");
    /* Y2Linux keeps /media/sd mounted read-only between writes; remount rw so
     * Rockbox can persist config.cfg, skin settings, resolution, and tagcache. */
    if (mount(NULL, "/media/sd", NULL, MS_REMOUNT, NULL) != 0)
        (void)system("mount -o remount,rw /media/sd >/dev/null 2>&1");
    return 0;
}

void y1_shutdown(void)
{
    sync();
    y1_fb_close();
}

bool y1_sysfs_write(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = write(fd, val, strlen(val));
    close(fd);
    return n > 0;
}

bool y1_sysfs_write_int(const char *path, int val)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", val);
    return y1_sysfs_write(path, buf);
}

bool y1_sysfs_read(const char *path, char *buf, size_t size)
{
    if (!buf || size == 0)
        return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, buf, size - 1);
    close(fd);
    if (n < 0)
        return false;
    buf[n] = '\0';
    return true;
}

bool y1_sysfs_read_int(const char *path, int *out_val)
{
    char buf[64];
    if (!y1_sysfs_read(path, buf, sizeof(buf)))
        return false;
    if (out_val)
        *out_val = atoi(buf);
    return true;
}

void y1_log_set_enabled(bool enabled) { g_log_enabled = enabled; }
bool y1_log_is_enabled(void) { return g_log_enabled; }
void y1_log_raw(const char *msg, size_t len)
{
    if (!g_log_enabled || !msg || len == 0)
        return;
    (void)write(STDERR_FILENO, msg, len);
    y2_ensure_log_fd();
    if (g_log_fd >= 0)
        (void)write(g_log_fd, msg, len);
}
void y1_log(const char *msg)
{
    if (g_log_enabled && msg)
        y1_log_raw(msg, strlen(msg));
}
void y1_logf(const char *fmt, ...)
{
    if (!g_log_enabled)
        return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        y1_log_raw(buf, (size_t)n);
}

/* ── Power / Battery / Haptics ───────────────────────────────────────────── */

int y1_battery_percent(void)
{
    int pct = 100;
    if (!y1_sysfs_read_int("/sys/class/power_supply/BAT0/capacity", &pct))
        return 100;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

int y1_battery_voltage_mv(void)
{
    int uv = 3900000;
    if (y1_sysfs_read_int("/sys/class/power_supply/BAT0/voltage_now", &uv))
        return uv / 1000;
    return 3900;
}

int y1_battery_current_ma(void)
{
    int ua = 0;
    if (y1_sysfs_read_int("/sys/class/power_supply/BAT0/current_now", &ua))
        return ua / 1000;
    return 0;
}

bool y1_battery_is_charging(void)
{
    char st[32] = "";
    if (y1_sysfs_read("/sys/class/power_supply/BAT0/status", st, sizeof(st)))
        return strncmp(st, "Charging", 8) == 0;
    return false;
}

bool y1_power_usb_online(void)
{
    int v = 0;
    return y1_sysfs_read_int("/sys/class/power_supply/y2-usb-presence/online", &v) && v != 0;
}

bool y1_power_usb_data_online(void)
{
    return y1_power_usb_online();
}

bool y1_vibrate_available(void)
{
    return access("/sys/class/timed_output/vibrator/enable", W_OK) == 0;
}

void y1_vibrate(int ms)
{
    if (ms > 0)
        y1_sysfs_write_int("/sys/class/timed_output/vibrator/enable", ms);
}

void y1_sys_poweroff(void)
{
    sync();
    (void)system("/usr/sbin/y2-platform poweroff >/dev/null 2>&1");
    reboot(RB_POWER_OFF);
    _exit(0);
}

void y1_sys_reboot(void)
{
    sync();
    (void)system("/usr/sbin/y2-platform reboot >/dev/null 2>&1");
    reboot(RB_AUTOBOOT);
    _exit(0);
}

/* ── Display (/dev/fb0 via DRM fbdev emulation) & Backlight ──────────────── */

static int g_fb_fd = -1;
static uint8_t *g_fb_mem = NULL;
static size_t g_fb_size = 0;
static int g_fb_w = 480;
static int g_fb_h = 360;
static int g_fb_bpp = 32;
static int g_fb_stride = 480 * 4;
static bool g_early_suspended = false;

int y1_fb_init(void)
{
    if (g_fb_fd >= 0 && g_fb_mem)
        return 0;

    g_fb_fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (g_fb_fd < 0) {
        y1_logf("[y2] open(/dev/fb0) failed: errno=%d (%s)\n", errno, strerror(errno));
        return -1;
    }

    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &vinfo) < 0 ||
        ioctl(g_fb_fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        y1_logf("[y2] fb ioctl failed: errno=%d (%s)\n", errno, strerror(errno));
        close(g_fb_fd);
        g_fb_fd = -1;
        return -1;
    }

    g_fb_w = (int)vinfo.xres;
    g_fb_h = (int)vinfo.yres;
    g_fb_bpp = (int)vinfo.bits_per_pixel;
    g_fb_stride = (int)finfo.line_length;
    g_fb_size = (size_t)finfo.smem_len;
    y1_logf("[y2] /dev/fb0: %dx%d bpp=%d stride=%d smem_len=%zu\n",
            g_fb_w, g_fb_h, g_fb_bpp, g_fb_stride, g_fb_size);

    g_fb_mem = (uint8_t *)mmap(NULL, g_fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
    if (g_fb_mem == MAP_FAILED) {
        y1_logf("[y2] mmap(/dev/fb0) failed: errno=%d (%s)\n", errno, strerror(errno));
        g_fb_mem = NULL;
        close(g_fb_fd);
        g_fb_fd = -1;
        return -1;
    }
    return 0;
}

void y1_fb_close(void)
{
    if (g_fb_mem) {
        munmap(g_fb_mem, g_fb_size);
        g_fb_mem = NULL;
    }
    if (g_fb_fd >= 0) {
        close(g_fb_fd);
        g_fb_fd = -1;
    }
}

bool y1_fb_is_ready(void) { return g_fb_fd >= 0 && g_fb_mem != NULL; }
int y1_fb_width(void) { return g_fb_w; }
int y1_fb_height(void) { return g_fb_h; }
int y1_fb_bpp(void) { return g_fb_bpp; }
int y1_fb_stride(void) { return g_fb_stride; }

void y1_fb_flip(void)
{
    /* DRM fbdev emulation updates synchronously on mmap writes */
}

void y1_fb_set_eco_mode(bool eco_on)
{
    if (g_fb_fd >= 0)
        ioctl(g_fb_fd, FBIOBLANK, eco_on ? FB_BLANK_POWERDOWN : FB_BLANK_UNBLANK);
}

static inline uint32_t rgb565_to_xrgb8888(uint16_t p)
{
    uint32_t r = ((p >> 11) & 0x1F) * 255 / 31;
    uint32_t g = ((p >> 5) & 0x3F) * 255 / 63;
    uint32_t b = (p & 0x1F) * 255 / 31;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

void y1_fb_blit_rgb565_rect(const uint16_t *src_base, int src_stride_px,
                            int x, int y, int w, int h,
                            y1_pixel_blend_fn blend_cb, void *blend_user)
{
    if (!g_fb_mem || !src_base)
        return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g_fb_w) w = g_fb_w - x;
    if (y + h > g_fb_h) h = g_fb_h - y;
    if (w <= 0 || h <= 0)
        return;

    size_t bpp_bytes = (g_fb_bpp == 32) ? 4u : 2u;
    if (g_fb_bpp == 16) {
        for (int row = 0; row < h; row++) {
            size_t row_off = (size_t)(y + row) * (size_t)g_fb_stride;
            if (row_off + (size_t)(x + w) * bpp_bytes > g_fb_size)
                break;
            const uint16_t *s = src_base + (y + row) * src_stride_px + x;
            uint16_t *d = (uint16_t *)(g_fb_mem + row_off) + x;
            if (blend_cb) {
                for (int col = 0; col < w; col++)
                    d[col] = blend_cb(x + col, y + row, s[col], blend_user);
            } else {
                memcpy(d, s, (size_t)w * 2);
            }
        }
    } else if (g_fb_bpp == 32) {
        for (int row = 0; row < h; row++) {
            size_t row_off = (size_t)(y + row) * (size_t)g_fb_stride;
            if (row_off + (size_t)(x + w) * bpp_bytes > g_fb_size)
                break;
            const uint16_t *s = src_base + (y + row) * src_stride_px + x;
            uint32_t *d = (uint32_t *)(g_fb_mem + row_off) + x;
            for (int col = 0; col < w; col++) {
                uint16_t px = blend_cb ? blend_cb(x + col, y + row, s[col], blend_user) : s[col];
                d[col] = rgb565_to_xrgb8888(px);
            }
        }
    }
}

void y1_fb_blit_rgb565_classic_scaled(const uint16_t *src_base, int src_stride_px,
                                      int x, int y, int w, int h,
                                      y1_pixel_blend_fn blend_cb, void *blend_user)
{
    (void)x; (void)y; (void)w; (void)h;
    if (!g_fb_mem || !src_base)
        return;
    for (int dy = 0; dy < g_fb_h; dy++) {
        int sy = (dy * 240) / g_fb_h;
        const uint16_t *srow = src_base + sy * src_stride_px;
        if (g_fb_bpp == 16) {
            uint16_t *drow = (uint16_t *)(g_fb_mem + dy * g_fb_stride);
            for (int dx = 0; dx < g_fb_w; dx++) {
                int sx = (dx * 320) / g_fb_w;
                uint16_t px = blend_cb ? blend_cb(sx, sy, srow[sx], blend_user) : srow[sx];
                drow[dx] = px;
            }
        } else if (g_fb_bpp == 32) {
            uint32_t *drow = (uint32_t *)(g_fb_mem + dy * g_fb_stride);
            for (int dx = 0; dx < g_fb_w; dx++) {
                int sx = (dx * 320) / g_fb_w;
                uint16_t px = blend_cb ? blend_cb(sx, sy, srow[sx], blend_user) : srow[sx];
                drow[dx] = rgb565_to_xrgb8888(px);
            }
        }
    }
}

void y1_fb_present_rgb565(const uint16_t *pixels_480x360)
{
    y1_fb_blit_rgb565_rect(pixels_480x360, 480, 0, 0, 480, 360, NULL, NULL);
}

void y1_fb_present_xrgb8888(const uint32_t *pixels_480x360)
{
    if (!g_fb_mem || !pixels_480x360 || g_fb_bpp != 32)
        return;
    for (int row = 0; row < g_fb_h && row < 360; row++) {
        memcpy(g_fb_mem + row * g_fb_stride, pixels_480x360 + row * 480, 480 * 4);
    }
}

bool y1_fb_display_raw_screen(const char *name, uint16_t *out_fb16,
                              int fb16_stride_px, bool classic_320x240)
{
    (void)name; (void)out_fb16; (void)fb16_stride_px; (void)classic_320x240;
    return false;
}

static int get_max_backlight(void)
{
    int max_b = 255;
    if (!y1_sysfs_read_int("/sys/class/backlight/y2-backlight/max_brightness", &max_b) || max_b <= 0)
        max_b = 255;
    return max_b;
}

void y1_backlight_set_raw(int val_0_to_255)
{
    if (val_0_to_255 < 0) val_0_to_255 = 0;
    if (val_0_to_255 > 255) val_0_to_255 = 255;
    int max_b = get_max_backlight();
    int scaled = (val_0_to_255 * max_b) / 255;
    y1_sysfs_write_int("/sys/class/backlight/y2-backlight/brightness", scaled);
}

void y1_backlight_set_percent(int pct_0_to_100)
{
    if (pct_0_to_100 < 0) pct_0_to_100 = 0;
    if (pct_0_to_100 > 100) pct_0_to_100 = 100;
    int max_b = get_max_backlight();
    int scaled = (pct_0_to_100 * max_b) / 100;
    y1_sysfs_write_int("/sys/class/backlight/y2-backlight/brightness", scaled);
}

int y1_backlight_get_raw(void)
{
    int cur = 128;
    int max_b = get_max_backlight();
    if (!y1_sysfs_read_int("/sys/class/backlight/y2-backlight/brightness", &cur))
        return 128;
    return (cur * 255) / max_b;
}

void y1_display_enter_early_suspend(void)
{
    g_early_suspended = true;
    y1_fb_set_eco_mode(true);
}

void y1_display_exit_early_suspend(void)
{
    g_early_suspended = false;
    y1_fb_set_eco_mode(false);
}

bool y1_display_is_early_suspended(void) { return g_early_suspended; }
void y1_power_set_idle_sleep(bool allow_suspend) { (void)allow_suspend; }

/* ── CPU / Wheel / Jack / Audio stubs (Y2Linux kernel handles DVFS/audio) ─ */

void y1_cpu_set_mode(int mode) { (void)mode; }
int  y1_cpu_get_mode(void) { return 1; }
void y1_cpu_set_dual_core(bool dual_core) { (void)dual_core; }
bool y1_cpu_is_dual_core(void) { return true; }
int  y1_cpu_get_freq_mhz(void) { return 1300; }
void y1_cpu_set_screen_off_clamp(bool screen_off) { (void)screen_off; }
void y1_cpu_boost_for_conversion(bool enable) { (void)enable; }

int  y1_input_init(void) { return 0; }
void y1_input_close(void) {}
int  y1_input_poll(struct y1_input_event *out_ev, int timeout_ms) { (void)out_ev; (void)timeout_ms; return 0; }
void y1_input_set_touch_scanning(bool enabled) { (void)enabled; }
bool y1_wheel_pads_available(void) { return false; }
void y1_wheel_pads_set_enabled(bool enable) { (void)enable; }
bool y1_wheel_pads_is_enabled(void) { return false; }
int  y1_wheel_pads_read_mask(void) { return 0; }
int  y1_wheel_pads_poll_delta(int *out_steps, int steps_per_rev) { (void)out_steps; (void)steps_per_rev; return 0; }
int  y1_wheel_pads_get_angle_q4(void) { return -1; }
int  y1_wheel_pads_get_angle_deg(void) { return -1; }
int  y1_wheel_pads_get_raw_velocity(void) { return 0; }
bool y1_wheel_pads_is_fast_scroll(void) { return false; }
int  y1_wheel_pads_abc_step_divider(void) { return 1; }
void y1_wheel_pads_flush_pending(void) {}
void y1_wheel_reload_config(void) {}
void y1_wheel_get_config(struct y1_wheel_config *out) { if (out) memset(out, 0, sizeof(*out)); }
bool y1_wheel_button_allowed(uint32_t btn) { (void)btn; return true; }

int  y1_jack_get_raw_state(void) { return 1; }
bool y1_jack_is_inserted(void) { return true; }
bool y1_jack_has_mic(void) { return false; }

int  y1_audio_open(unsigned long sample_rate) { (void)sample_rate; return 0; }
void y1_audio_close(void) {}
void y1_audio_reinit_if_open(void) {}
void y1_audio_mark_suspended(bool full_mem_suspend) { (void)full_mem_suspend; }
bool y1_audio_is_open(void) { return false; }
int  y1_audio_get_fd(void) { return -1; }
bool y1_audio_set_sample_rate(unsigned long sample_rate) { (void)sample_rate; return true; }
void y1_audio_set_hp_analog_gain(int idx_l, int idx_r) { (void)idx_l; (void)idx_r; }
void y1_audio_set_dma_running(bool running) { (void)running; }
bool y1_audio_set_deep_idle(bool allow_cpu_powerdown) { (void)allow_cpu_powerdown; return true; }

/* ── Bluetooth via Y2Linux y2-platform / y2-radiod / BlueALSA (NO Wi-Fi) ─── */

static bool g_bt_enabled = false;
static bool g_bt_connected = false;
static char g_bt_connected_mac[32] = "";
static char g_bt_connected_name[64] = "";

static bool parse_mac_le(const char *mac_str, uint8_t out_le[6])
{
    unsigned int b[6];
    if (sscanf(mac_str, "%02x:%02x:%02x:%02x:%02x:%02x",
               &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) != 6)
        return false;
    for (int i = 0; i < 6; i++)
        out_le[i] = (uint8_t)b[i];
    return true;
}

static void format_mac_from_le(const uint8_t le[6], char out[24])
{
    snprintf(out, 24, "%02X:%02X:%02X:%02X:%02X:%02X",
             le[5], le[4], le[3], le[2], le[1], le[0]);
}

static int query_bt_devices(const char *cmd, struct y1_bt_device *out_devs, int max_devs, bool mark_paired)
{
    if (!out_devs || max_devs <= 0)
        return 0;
    FILE *fp = popen(cmd, "r");
    if (!fp)
        return 0;
    int count = 0;
    char line[256];
    while (count < max_devs && fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "Device ", 7) != 0)
            continue;
        char mac[24] = "";
        const char *p = line + 7;
        if (strlen(p) < 17)
            continue;
        memcpy(mac, p, 17);
        mac[17] = '\0';
        uint8_t bd[6];
        if (!parse_mac_le(mac, bd))
            continue;

        struct y1_bt_device *dev = &out_devs[count];
        memset(dev, 0, sizeof(*dev));
        memcpy(dev->bdaddr, bd, 6);
        const char *name = (p[17] == ' ') ? p + 18 : mac;
        size_t nlen = strcspn(name, "\r\n");
        if (nlen >= sizeof(dev->name))
            nlen = sizeof(dev->name) - 1;
        memcpy(dev->name, name, nlen);
        dev->name[nlen] = '\0';
        dev->paired = mark_paired;
        dev->connected = (g_bt_connected && strcasecmp(g_bt_connected_mac, mac) == 0);
        dev->volume = -1000;
        dev->receiver_volume = -1000;
        count++;
    }
    pclose(fp);
    return count;
}

static void refresh_bt_connected(void)
{
    struct y1_bt_device tmp[1];
    if (query_bt_devices("bluetoothctl devices Connected 2>/dev/null", tmp, 1, true) > 0) {
        g_bt_connected = true;
        format_mac_from_le(tmp[0].bdaddr, g_bt_connected_mac);
        snprintf(g_bt_connected_name, sizeof(g_bt_connected_name), "%s", tmp[0].name);
        y2_pcm_set_bt_device(g_bt_connected_mac);
    } else {
        g_bt_connected = false;
        g_bt_connected_mac[0] = '\0';
        g_bt_connected_name[0] = '\0';
    }
}

void y1_bt_init(void)
{
    g_bt_enabled = (access("/data/bluetooth/enabled", F_OK) == 0);
    if (g_bt_enabled)
        refresh_bt_connected();
}

void y1_bt_set_callbacks(const struct y1_bt_callbacks *cbs) { (void)cbs; }
void y1_bt_set_receiver_auto_connect(bool enable) { (void)enable; }
void y1_bt_set_receiver_mode(bool enable) { (void)enable; }

bool y1_bt_is_enabled(void) { return g_bt_enabled; }

void y1_bt_set_enabled(bool enable)
{
    g_bt_enabled = enable;
    if (enable) {
        (void)system("/usr/sbin/y2-platform bluetooth on >/dev/null 2>&1 || bluetoothctl power on >/dev/null 2>&1 &");
    } else {
        (void)system("/usr/sbin/y2-platform bluetooth off >/dev/null 2>&1 || bluetoothctl power off >/dev/null 2>&1 &");
        g_bt_connected = false;
        g_bt_connected_mac[0] = '\0';
        g_bt_connected_name[0] = '\0';
        y2_pcm_set_bt_device(NULL);
    }
}

bool y1_bt_is_connected(void) { return g_bt_connected; }
bool y1_bt_is_receiver_mode(void) { return false; }
bool y1_bt_receiver_send_control(enum y1_bt_receiver_command command) { (void)command; return false; }
enum y1_bt_state y1_bt_get_state(void) { return g_bt_connected ? Y1_BT_STATE_CONNECTED : (g_bt_enabled ? Y1_BT_STATE_IDLE : Y1_BT_STATE_OFF); }
const char *y1_bt_get_status_str(void) { return g_bt_connected ? "Connected" : (g_bt_enabled ? "On" : "Off"); }
const char *y1_bt_get_connected_name(void) { return g_bt_connected_name; }

int y1_bt_start_scan(void)
{
    return system("bluetoothctl --timeout 10 scan on >/dev/null 2>&1 &");
}
bool y1_bt_is_scanning(void) { return false; }

int y1_bt_get_devices(struct y1_bt_device *out_devs, int max_devs)
{
    refresh_bt_connected();
    return query_bt_devices("bluetoothctl devices 2>/dev/null", out_devs, max_devs, false);
}

int y1_bt_get_paired_devices(struct y1_bt_device *out_devs, int max_devs)
{
    refresh_bt_connected();
    return query_bt_devices("bluetoothctl devices Paired 2>/dev/null", out_devs, max_devs, true);
}

int y1_bt_get_new_devices(struct y1_bt_device *out_devs, int max_devs)
{
    return query_bt_devices("bluetoothctl devices 2>/dev/null", out_devs, max_devs, false);
}

int y1_bt_connect_device(const uint8_t bdaddr[6])
{
    char mac[24];
    format_mac_from_le(bdaddr, mac);
    char cmd[256];
    snprintf(cmd, sizeof(cmd),
             "bluetoothctl pair %s >/dev/null 2>&1; bluetoothctl trust %s >/dev/null 2>&1; bluetoothctl connect %s >/dev/null 2>&1",
             mac, mac, mac);
    int r = system(cmd);
    refresh_bt_connected();
    if (r == 0 || g_bt_connected) {
        g_bt_connected = true;
        snprintf(g_bt_connected_mac, sizeof(g_bt_connected_mac), "%s", mac);
        y2_pcm_set_bt_device(mac);
        return 0;
    }
    return -1;
}

int y1_bt_connect_device_with_pin(const uint8_t bdaddr[6], const char *pin)
{
    (void)pin;
    return y1_bt_connect_device(bdaddr);
}

void y1_bt_disconnect(void)
{
    if (g_bt_connected_mac[0]) {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "bluetoothctl disconnect %s >/dev/null 2>&1", g_bt_connected_mac);
        (void)system(cmd);
    } else {
        (void)system("bluetoothctl disconnect >/dev/null 2>&1");
    }
    g_bt_connected = false;
    g_bt_connected_mac[0] = '\0';
    g_bt_connected_name[0] = '\0';
    y2_pcm_set_bt_device(NULL);
}

void y1_bt_forget_device(const uint8_t bdaddr[6])
{
    char mac[24];
    format_mac_from_le(bdaddr, mac);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "bluetoothctl remove %s >/dev/null 2>&1", mac);
    (void)system(cmd);
    if (strcasecmp(g_bt_connected_mac, mac) == 0) {
        g_bt_connected = false;
        g_bt_connected_mac[0] = '\0';
        g_bt_connected_name[0] = '\0';
        y2_pcm_set_bt_device(NULL);
    }
}

bool y1_bt_a2dp_is_streaming(void) { return g_bt_connected; }
uint8_t y1_bt_receiver_get_play_status(void) { return 0; }
uint32_t y1_bt_receiver_art_generation(void) { return 0; }
void y1_bt_a2dp_write_pcm(const void *buf, size_t bytes, unsigned long sampr) { (void)buf; (void)bytes; (void)sampr; }
size_t y1_bt_a2dp_get_ring_free(void) { return 0; }
void y1_bt_store_active_volume(int vol) { (void)vol; }
int y1_bt_get_active_device_volume(void) { return -1; }
int y1_bt_get_device_codec(const uint8_t bdaddr[6]) { (void)bdaddr; return 0; }
void y1_bt_set_device_codec(const uint8_t bdaddr[6], int codec) { (void)bdaddr; (void)codec; }
int y1_bt_get_active_device_codec(void) { return 0; }
void y1_bt_set_active_device_codec(int codec) { (void)codec; }
void y1_bt_update_metadata(const char *t, const char *a, const char *al, uint32_t d, uint32_t p, uint8_t s)
{ (void)t; (void)a; (void)al; (void)d; (void)p; (void)s; }
void y1_bt_get_receiver_metadata(char *t, size_t ts, char *a, size_t as, char *al, size_t als)
{ if (t && ts) t[0] = 0; if (a && as) a[0] = 0; if (al && als) al[0] = 0; }
void y1_bt_get_receiver_play_info(uint8_t *ps, uint32_t *pos, uint32_t *dur)
{ if (ps) *ps = 0; if (pos) *pos = 0; if (dur) *dur = 0; }
bool y1_bt_poll_connection_notify(bool *c, char *nb, size_t ns) { (void)c; (void)nb; (void)ns; return false; }
bool y1_bt_get_active_bdaddr(uint8_t out_bd[6]) { (void)out_bd; return false; }
void y1_bt_start_mic(void) {}
void y1_bt_stop_mic(void) {}
ssize_t y1_bt_read_mic_pcm(void *out_buf, size_t max_bytes) { (void)out_buf; (void)max_bytes; return 0; }

bool y1_ipod_native_is_active(void) { return false; }
bool y1_ipod_native_record_play(const char *path, uint32_t play_inc, uint32_t last_played, uint32_t bookmark_ms)
{ (void)path; (void)play_inc; (void)last_played; (void)bookmark_ms; return false; }
bool y1_ipod_native_record_rating(const char *path, int rating) { (void)path; (void)rating; return false; }
void y1_ipod_native_invalidate(void) {}
void y1_ipod_native_free_ramcache(struct y1_ipod_ramcache_data *data) { (void)data; }
bool y1_ipod_native_load_ramcache(struct y1_ipod_ramcache_data *out) { (void)out; return false; }
bool y1_ipod_native_has_albumart(const char *path) { (void)path; return false; }
bool y1_ipod_native_load_albumart_rgb565(const char *path, uint16_t **out, int *w, int *h)
{ (void)path; (void)out; (void)w; (void)h; return false; }
int y1_ipod_native_playlist_count(void) { return 0; }
const char *y1_ipod_native_playlist_name(int idx) { (void)idx; return ""; }
int y1_ipod_native_playlist_track_count(int idx) { (void)idx; return 0; }
const char *y1_ipod_native_playlist_track_path(int idx, int t) { (void)idx; (void)t; return NULL; }
bool y1_ipod_native_save_playlist(int idx, const char **paths, int count)
{ (void)idx; (void)paths; (void)count; return false; }
int y1_ipod_photo_count(void) { return 0; }
bool y1_ipod_photo_get_info(int idx, struct y1_ipod_photo_info *info) { (void)idx; (void)info; return false; }
bool y1_ipod_photo_load_rgb565(int idx, uint16_t **out, int *w, int *h)
{ (void)idx; (void)out; (void)w; (void)h; return false; }

void y1_audio_suspend_if_idle(void) {}
void y1_boot_boost_finish(void) {}
bool y1_button_hold_active(void) { return false; }
void y1_set_cpu_cores_setting(int cores) { (void)cores; }
void y1_set_cpu_mode(int mode) { (void)mode; }
void y1_set_menu_nav_mode(bool nav_mode) { (void)nav_mode; }
void y1_set_screen_off_power_mode(bool off) { (void)off; }
void y1_set_touch_scanning(bool enabled) { (void)enabled; }
uint32_t y1_wheel_pads_get_touch_gen(void) { return 0; }
