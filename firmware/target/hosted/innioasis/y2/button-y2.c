/*
 * Innioasis Y2 (Reborn / Y2Linux) Input / Button / Wheel Driver
 * Reads Linux evdev devices:
 *   - gpio-keys: KEY_LEFT, KEY_BACK, KEY_RIGHT, KEY_PLAYPAUSE, KEY_ENTER
 *   - mt6582-keypad: KEY_VOLUMEDOWN, KEY_VOLUMEUP
 *   - mt6323-keys: KEY_POWER
 *   - apt32f-wheel: KEY_UP, KEY_PAGEUP, KEY_DOWN, KEY_PAGEDOWN
 */
#define RB_FILESYSTEM_OS
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "button.h"
#include "button-target.h"
#include "kernel.h"
#include "backlight.h"
#include "system.h"

#define MAX_EVDEV_FDS 16

static int ev_fds[MAX_EVDEV_FDS];
static int ev_fd_count = 0;
static volatile int current_buttons = BUTTON_NONE;
static volatile int pending_wheel_fwd = 0;
static volatile int pending_wheel_back = 0;
static volatile bool input_running = false;
static pthread_t input_thread;

static int map_keycode_to_button(uint16_t code)
{
    switch (code) {
        case KEY_ENTER:
        case KEY_OK:
        case KEY_SELECT:
            return BUTTON_SELECT;
        case KEY_BACK:
        case KEY_ESC:
        case KEY_MENU:
            return BUTTON_MENU;
        case KEY_LEFT:
        case KEY_PREVIOUSSONG:
            return BUTTON_LEFT;
        case KEY_RIGHT:
        case KEY_NEXTSONG:
            return BUTTON_RIGHT;
        case KEY_PLAYPAUSE:
        case KEY_PLAY:
        case KEY_PAUSE:
            return BUTTON_PLAY;
        case KEY_VOLUMEUP:
            return BUTTON_SCROLL_FWD;
        case KEY_VOLUMEDOWN:
            return BUTTON_SCROLL_BACK;
        case KEY_POWER:
            return BUTTON_PLAY;
        default:
            return BUTTON_NONE;
    }
}

static void *y2_input_loop(void *arg)
{
    (void)arg;
    struct pollfd pfds[MAX_EVDEV_FDS];

    while (input_running) {
        int n = ev_fd_count;
        if (n <= 0) {
            usleep(50000);
            continue;
        }
        for (int i = 0; i < n; i++) {
            pfds[i].fd = ev_fds[i];
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }

        int ret = poll(pfds, (nfds_t)n, 100);
        if (ret <= 0)
            continue;

        for (int i = 0; i < n; i++) {
            if (!(pfds[i].revents & POLLIN))
                continue;
            struct input_event ev;
            while (read(pfds[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type != EV_KEY)
                    continue;

                /* Wheel events from apt32f-wheel.c — defer posting to button_read_device()
                 * so we never call Rockbox kernel APIs from a raw pthread. */
                if (ev.value != 0) {
                    if (ev.code == KEY_UP || ev.code == KEY_PAGEUP) {
                        pending_wheel_back++;
                        continue;
                    }
                    if (ev.code == KEY_DOWN || ev.code == KEY_PAGEDOWN) {
                        pending_wheel_fwd++;
                        continue;
                    }
                }

                int btn = map_keycode_to_button(ev.code);
                if (btn != BUTTON_NONE) {
                    if (ev.value)
                        current_buttons |= btn;
                    else
                        current_buttons &= ~btn;
                }
            }
        }
    }
    return NULL;
}

void button_init_device(void)
{
    if (input_running)
        return;

    ev_fd_count = 0;
    DIR *dir = opendir("/dev/input");
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL && ev_fd_count < MAX_EVDEV_FDS) {
            if (strncmp(ent->d_name, "event", 5) != 0)
                continue;
            char path[300];
            snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
            int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0)
                ev_fds[ev_fd_count++] = fd;
        }
        closedir(dir);
    }

    current_buttons = BUTTON_NONE;
    input_running = true;
    pthread_create(&input_thread, NULL, y2_input_loop, NULL);
}

void button_close_device(void)
{
    if (!input_running)
        return;
    input_running = false;
    pthread_join(input_thread, NULL);
    for (int i = 0; i < ev_fd_count; i++) {
        if (ev_fds[i] >= 0)
            close(ev_fds[i]);
    }
    ev_fd_count = 0;
    current_buttons = BUTTON_NONE;
}

int button_read_device(int *data)
{
    if (data)
        *data = 0;
    while (pending_wheel_fwd > 0) {
        pending_wheel_fwd--;
        backlight_on();
        button_queue_post(BUTTON_SCROLL_FWD, 1);
    }
    while (pending_wheel_back > 0) {
        pending_wheel_back--;
        backlight_on();
        button_queue_post(BUTTON_SCROLL_BACK, 1);
    }
    return current_buttons;
}

bool button_hold(void)
{
    return false;
}

bool headphones_inserted(void)
{
    /* Check ALSA/sysfs jack state; default true if unknown so audio plays */
    FILE *f = fopen("/sys/class/switch/h2w/state", "r");
    if (f) {
        int val = 0;
        if (fscanf(f, "%d", &val) == 1) {
            fclose(f);
            return val != 0;
        }
        fclose(f);
    }
    return true;
}

int y1_wait_for_input_events(int timeout_ms)
{
    if (timeout_ms > 0)
        usleep((useconds_t)timeout_ms * 1000u);
    return 0;
}
