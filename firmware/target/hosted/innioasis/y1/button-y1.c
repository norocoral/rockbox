/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 Antigravity
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 ****************************************************************************/
#define RB_FILESYSTEM_OS
#include <linux/input.h>
#include <stdbool.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>

#include "button.h"
#include "button-target.h"
#include "kernel.h"
#include "sysfs.h"
#include "settings.h"
#include "powermgmt.h"
#include "power.h"
#include "y1-log.h"
#include "bt-y1.h"
#include "liby1.h"

#ifndef KEY_HEADSETHOOK
#define KEY_HEADSETHOOK 226
#endif
#ifndef KEY_SEND
#define KEY_SEND        231
#endif
#ifndef KEY_HANGUEL
#define KEY_HANGUEL     122
#endif
#ifndef KEY_STOPCD
#define KEY_STOPCD      166
#endif

/* Headphone Inline Remote (MFB) State Machine */
static bool mfb_is_down = false;
static long mfb_press_tick = 0;
static long mfb_last_release_tick = 0;
static int  mfb_click_count = 0;
static bool mfb_hold_2s_fired = false;
static bool mfb_hold_5s_fired = false;
static bool mfb_waiting_5s = false;
static long mfb_hold_2s_tick = 0;
static long mfb_last_pmic_check = 0;

/* Double-click MENU button tracking for HOLD mode toggle */
static bool y1_menu_nav_mode = false;
static bool menu_is_down = false;
static long menu_press_tick = 0;
static long menu_release_tick = 0;
static int  menu_click_count = 0;
static bool menu_double_clicked = false;
static bool menu_long_press_fired = false;
static long menu_next_repeat_tick = 0;

extern bool is_keys_locked(void);
extern void backlight_on(void);

void y1_set_menu_nav_mode(bool nav_mode)
{
    bool next = nav_mode && !is_keys_locked();
    if (y1_menu_nav_mode != next)
    {
        extern void button_clear_stuck_bitmap(void);
        y1_menu_nav_mode = next;
        menu_is_down = false;
        menu_click_count = 0;
        menu_double_clicked = false;
        menu_long_press_fired = false;
        button_clear_stuck_bitmap();
    }
}

static void y1_kmsg_log(const char *msg)
{
    y1_log(msg);
}

static inline int mfb_action_to_multimedia_btn(int action)
{
    switch(action)
    {
        case MFB_ACTION_PLAYPAUSE: return BUTTON_MULTIMEDIA_PLAYPAUSE;
        case MFB_ACTION_NEXT:      return BUTTON_MULTIMEDIA_NEXT;
        case MFB_ACTION_PREV:      return BUTTON_MULTIMEDIA_PREV;
        case MFB_ACTION_VOL_UP:    return BUTTON_MULTIMEDIA_VOLUME_UP;
        case MFB_ACTION_VOL_DOWN:  return BUTTON_MULTIMEDIA_VOLUME_DOWN;
        case MFB_ACTION_FFWD:      return BUTTON_MULTIMEDIA_FFWD;
        case MFB_ACTION_REW:       return BUTTON_MULTIMEDIA_REW;
        case MFB_ACTION_KEYLOCK:   return BUTTON_MULTIMEDIA_KEYLOCK;
        case MFB_ACTION_MUTE:      return BUTTON_MULTIMEDIA_MUTE;
        default:                   return 0;
    }
}

static void y1_trigger_mfb_action(int action_setting)
{
#if defined(INNIOASIS_Y1)
    if (action_setting == MFB_ACTION_TRANSPARENCY)
    {
        bool next = !y1_audio_get_transparency();
        if (y1_audio_set_transparency(next, global_settings.y1_transparency_vol))
            global_settings.y1_transparency_mode = next;
        else
            global_settings.y1_transparency_mode = false;
        return;
    }
#endif
    int btn = mfb_action_to_multimedia_btn(action_setting);
    if (btn != 0)
    {
#if defined(INNIOASIS_Y1)
        if (y1_bt_is_receiver_mode())
        {
            switch (action_setting)
            {
                case MFB_ACTION_PLAYPAUSE:
                    y1_bt_receiver_send_control(Y1_BT_RECEIVER_PLAY_PAUSE);
                    return;
                case MFB_ACTION_NEXT:
                    y1_bt_receiver_send_control(Y1_BT_RECEIVER_NEXT);
                    return;
                case MFB_ACTION_PREV:
                    y1_bt_receiver_send_control(Y1_BT_RECEIVER_PREVIOUS);
                    return;
                case MFB_ACTION_FFWD:
                    y1_bt_receiver_send_control(Y1_BT_RECEIVER_SEEK_FORWARD);
                    return;
                case MFB_ACTION_REW:
                    y1_bt_receiver_send_control(Y1_BT_RECEIVER_SEEK_BACKWARD);
                    return;
                case MFB_ACTION_VOL_UP:
                case MFB_ACTION_VOL_DOWN:
                    if (global_settings.bt_receiver_full_volume)
                        return;
                    break;
                default:
                    break;
            }
        }
#endif
        char kbuf[80];
        snprintf(kbuf, sizeof(kbuf), "[button-y1] MFB trigger action=%d -> 0x%08x\n", action_setting, btn);
        y1_kmsg_log(kbuf);
        button_queue_post(btn, 0);
        button_queue_post(btn | BUTTON_REL, 0);
    }
    /* Release the temporary MFB wakelock if screen is suspended and audio stays paused */
    extern bool y1_playback_active(void);
    extern bool y1_audio_suspend_if_idle(void);
    if (y1_display_is_early_suspended() && !y1_playback_active() &&
        action_setting != MFB_ACTION_PLAYPAUSE && y1_audio_suspend_if_idle())
        y1_power_set_idle_sleep(true);
}

static void y1_mfb_tick(void)
{
    long now = current_tick;

    /* 0. Handle MENU button hold for Quickscreen */
    if (menu_is_down && menu_click_count == 1)
    {
        if (!menu_long_press_fired)
        {
            if (TIME_AFTER(now, menu_press_tick + (HZ * 28 / 100)))
            {
                menu_long_press_fired = true;
                menu_click_count = 0;
                /* Post pre-button then repeat event to trigger Quickscreen */
                button_queue_post(BUTTON_MENU, 0);
                button_queue_post(BUTTON_MENU | BUTTON_REPEAT, 0);
                menu_next_repeat_tick = now + (HZ * 15 / 100);
            }
        }
        else
        {
            if (TIME_AFTER(now, menu_next_repeat_tick))
            {
                menu_next_repeat_tick = now + (HZ * 15 / 100);
                button_queue_post(BUTTON_MENU | BUTTON_REPEAT, 0);
            }
        }
    }
    /* Handle MENU single click timeout:
     * 100ms when unlocked for snappy, instantaneous Back/Menu response.
     * When locked, single-click is dropped so screen stays dark and quiet. */
    else if (!menu_is_down && menu_click_count == 1)
    {
        int single_click_timeout = is_keys_locked() ? (HZ * 45 / 100) : (HZ * 10 / 100);
        if (TIME_AFTER(now, menu_release_tick + single_click_timeout))
        {
            menu_click_count = 0;
            if (!is_keys_locked())
            {
                button_queue_post(BUTTON_MENU, 0);
                button_queue_post(BUTTON_MENU | BUTTON_REL, 0);
            }
        }
    }

    /* 1. Handle continued hold from 2s -> 5s via MT6323 PMIC ACCDET_MEM_IN (0x0794) */
    if (mfb_waiting_5s)
    {
        if (TIME_AFTER(now, mfb_last_pmic_check + (HZ / 10)))
        {
            mfb_last_pmic_check = now;
            int reg = y1_read_pmic_reg(0x0794);
            /* Bits 7:6 of 0x0794 are comparator AB: 0 means MFB is still shorted to GND */
            if (reg < 0 || ((reg >> 6) & 3) != 0)
            {
                /* Released before 5s: trigger the 2s hold action now */
                mfb_waiting_5s = false;
                y1_write_pmic_reg(0x0786, 0x0180, 0xffff);
                y1_write_pmic_reg(0x0788, 0x0180, 0xffff);
                y1_trigger_mfb_action(global_settings.mfb_hold_2s);
            }
            else if (TIME_AFTER(now, mfb_hold_2s_tick + (3 * HZ) + (HZ / 5)))
            {
                /* Held continuously for 5s total (~1.8s kernel + 3.2s continued): trigger 5s action */
                mfb_waiting_5s = false;
                mfb_hold_5s_fired = true;
                y1_write_pmic_reg(0x0786, 0x0180, 0xffff);
                y1_write_pmic_reg(0x0788, 0x0180, 0xffff);
                y1_trigger_mfb_action(global_settings.mfb_hold_5s);
            }
        }
        return;
    }

    /* 2. Handle standard key-down hold timing (if driver holds key down) */
    if (mfb_is_down)
    {
        long held = now - mfb_press_tick;
        if (!mfb_hold_2s_fired && held >= (2 * HZ))
        {
            mfb_hold_2s_fired = true;
            mfb_click_count = 0;
            if (global_settings.mfb_hold_5s == MFB_ACTION_NONE)
            {
                y1_trigger_mfb_action(global_settings.mfb_hold_2s);
            }
        }
        if (!mfb_hold_5s_fired && held >= (5 * HZ))
        {
            mfb_hold_5s_fired = true;
            y1_trigger_mfb_action(global_settings.mfb_hold_5s);
        }
    }
    else if (mfb_click_count > 0)
    {
        /* Multi-click detection window (400 ms for responsive fast multi-clicks) */
        if (TIME_AFTER(now, mfb_last_release_tick + (HZ * 40 / 100)))
        {
            int clicks = mfb_click_count;
            mfb_click_count = 0;
            if (clicks == 1)
            {
                y1_trigger_mfb_action(global_settings.mfb_single_click);
            }
            else if (clicks == 2)
            {
                y1_trigger_mfb_action(global_settings.mfb_double_click);
            }
            else if (clicks >= 3)
            {
                y1_trigger_mfb_action(global_settings.mfb_triple_click);
            }
        }
    }
}

bool button_handle_key_event(int keycode, int value, bool is_accdet)
{
    /*
     * When not in nav mode (Quickscreen / games), double click MENU toggles Lock (HOLD).
     * In nav mode (Quickscreen / games), MENU acts directly as an UP/action button.
     * Single click opens Menu / Back. Long press triggers Quickscreen.
     */
    if (!is_accdet && (keycode == KEY_BACK || keycode == 158 ||
                       keycode == KEY_MENU || keycode == 139))
    {
        if (y1_menu_nav_mode)
        {
            /* Direct mode for Quickscreen / games: zero delay, standard repeat, never lock */
            return false;
        }

        long now = current_tick;
        if (value == 1) /* Key DOWN */
        {
            if (!menu_is_down)
            {
                menu_is_down = true;
                menu_press_tick = now;
                menu_long_press_fired = false;

                int double_click_window = is_keys_locked() ? (HZ * 45 / 100) : (HZ * 22 / 100);
                if (menu_click_count == 1 && TIME_BEFORE(now, menu_release_tick + double_click_window))
                {
                    /* Double click confirmed: toggle HOLD via main queue */
                    menu_click_count = 0;
                    menu_double_clicked = true;
                    y1_power_set_idle_sleep(false);
                    y1_kmsg_log("[button-y1] MENU double-click -> toggle HOLD\n");
                    button_queue_post(BUTTON_MULTIMEDIA_KEYLOCK, 0);
                    button_queue_post(BUTTON_MULTIMEDIA_KEYLOCK | BUTTON_REL, 0);
                    return true;
                }
                else
                {
                    menu_click_count = 1;
                }
            }
            return true;
        }
        else if (value == 0) /* Key UP */
        {
            if (!menu_is_down)
                return false;
            menu_is_down = false;
            menu_release_tick = now;
            if (menu_double_clicked)
            {
                menu_double_clicked = false;
                return true;
            }
            if (menu_long_press_fired)
            {
                menu_long_press_fired = false;
                menu_click_count = 0;
                button_queue_post(BUTTON_MENU | BUTTON_REL, 0);
                return true;
            }
            return true;
        }
        return true;
    }

    /*
     * On the MediaTek MT6572 (g368_nyx) kernel, the ACCDET headset driver never
     * emits KEY_HEADSETHOOK (226). Instead, on the "ACCDET" input device it emits:
     *   - Short press MFB: KEY_PLAYPAUSE (164) (or KEY_SEND = 231) as down+up pulse
     *   - Long press MFB (~1.8s): KEY_STOPCD (166) (or KEY_HANGUEL = 122) as down+up pulse
     *   - Inline UP (+): KEY_PREVIOUSSONG (165) (or KEY_VOLUMEUP = 115)
     *   - Inline DOWN (-): KEY_NEXTSONG (163) (or KEY_VOLUMEDOWN = 114)
     */
    bool is_mfb_long = (keycode == KEY_STOPCD || keycode == 166 ||
                        keycode == KEY_HANGUEL || keycode == 122);
    bool is_mfb_short = (keycode == KEY_HEADSETHOOK || keycode == 226 ||
                         keycode == KEY_SEND || keycode == 231 ||
                         keycode == 169 /* KEY_PHONE */ ||
                         (is_accdet && (keycode == KEY_PLAYPAUSE || keycode == 164 ||
                                        keycode == KEY_PLAY || keycode == 207 ||
                                        keycode == 119 /* KEY_PAUSE */)));

    if (is_accdet || is_mfb_long || is_mfb_short)
    {
        char kbuf[96];
        snprintf(kbuf, sizeof(kbuf), "[button-y1] ACCDET event: code=%d val=%d is_accdet=%d\n",
                 keycode, value, is_accdet ? 1 : 0);
        y1_kmsg_log(kbuf);
    }

    /* Handle 3-button headset inline UP / DOWN buttons on ACCDET device */
    if (is_accdet && !is_mfb_short && !is_mfb_long)
    {
        if (keycode == 165 /* KEY_PREVIOUSSONG */ || keycode == KEY_VOLUMEUP)
        {
            if (value != 0)
                button_queue_post(BUTTON_MULTIMEDIA_VOLUME_UP, 0);
            return true;
        }
        if (keycode == 163 /* KEY_NEXTSONG */ || keycode == KEY_VOLUMEDOWN)
        {
            if (value != 0)
                button_queue_post(BUTTON_MULTIMEDIA_VOLUME_DOWN, 0);
            return true;
        }
    }

    if (!is_mfb_short && !is_mfb_long)
        return false;

    /* Keep CPU awake through the 400ms multi-click / hold detection window
     * even when the screen is off, without waking the display. */
    y1_power_set_idle_sleep(false);

    long now = current_tick;

    /* Keep ACCDET_DEBOUNCE0 (0x0786 - press) and ACCDET_DEBOUNCE1 (0x0788 - release)
     * responsive (11.7ms instead of 62.5ms - 125ms) so rapid multi-clicks are reliably detected */
    y1_write_pmic_reg(0x0786, 0x0180, 0xffff);
    y1_write_pmic_reg(0x0788, 0x0180, 0xffff);

    if (is_mfb_long)
    {
        /* Kernel multi_key_detection emits KEY_STOPCD (166) after ~1.8s hold */
        if (value != 0)
        {
            mfb_is_down = false;
            mfb_click_count = 0;
            mfb_hold_2s_fired = true;
            mfb_hold_5s_fired = false;

            int reg = y1_read_pmic_reg(0x0794);
            if (global_settings.mfb_hold_5s != MFB_ACTION_NONE &&
                reg >= 0 && ((reg >> 6) & 3) == 0)
            {
                /* MFB is still held down and 5s action is configured: monitor for 5s hold */
                mfb_waiting_5s = true;
                mfb_hold_2s_tick = now;
                mfb_last_pmic_check = now;
            }
            else
            {
                mfb_waiting_5s = false;
                y1_trigger_mfb_action(global_settings.mfb_hold_2s);
            }
        }
        return true;
    }

    /* Short press MFB event */
    if (value != 0) /* Key DOWN */
    {
        mfb_waiting_5s = false;
        if (!mfb_is_down)
        {
            mfb_is_down = true;
            mfb_press_tick = now;
            mfb_hold_2s_fired = false;
            mfb_hold_5s_fired = false;
        }
    }
    else /* Key UP */
    {
        if (mfb_is_down)
        {
            mfb_is_down = false;
            if (mfb_hold_2s_fired && !mfb_hold_5s_fired &&
                global_settings.mfb_hold_5s != MFB_ACTION_NONE)
            {
                y1_trigger_mfb_action(global_settings.mfb_hold_2s);
            }
            else if (!mfb_hold_2s_fired && !mfb_hold_5s_fired)
            {
                mfb_click_count++;
                mfb_last_release_tick = now;
                if (mfb_click_count >= 3)
                {
                    mfb_click_count = 0;
                    y1_trigger_mfb_action(global_settings.mfb_triple_click);
                }
            }
        }
        else
        {
            /* Rapid pulse where UP arrived without prior down: count as click */
            mfb_click_count++;
            mfb_last_release_tick = now;
            if (mfb_click_count >= 3)
            {
                mfb_click_count = 0;
                y1_trigger_mfb_action(global_settings.mfb_triple_click);
            }
        }
    }

    return true;
}

bool y1_button_hold_active(void)
{
    return menu_is_down || (menu_click_count > 0) ||
           mfb_is_down || mfb_waiting_5s || (mfb_click_count > 0);
}

void y1_mfb_init(void)
{
    static bool inited = false;
    if (!inited) {
        y1_pmic_tune_accdet_debounce();
        tick_add_task(y1_mfb_tick);
        inited = true;
    }
}

int button_map(int keycode)
{
    uint32_t btn = y1_input_map_keycode(keycode);
    switch (btn)
    {
        case Y1_BTN_SCROLL_BACK: return BUTTON_SCROLL_BACK;
        case Y1_BTN_SCROLL_FWD:  return BUTTON_SCROLL_FWD;
        case Y1_BTN_SELECT:      return BUTTON_SELECT;
        case Y1_BTN_MENU:        return BUTTON_MENU;
        case Y1_BTN_PLAY:        return BUTTON_PLAY;
        case Y1_BTN_LEFT:        return BUTTON_LEFT;
        case Y1_BTN_RIGHT:       return BUTTON_RIGHT;
        default:                 return 0;
    }
}

bool headphones_has_mic(void)
{
    headphones_inserted();
    return y1_jack_has_mic();
}

int y1_headphones_raw_state(void)
{
    headphones_inserted();
    return y1_jack_get_raw_state();
}

bool headphones_inserted(void)
{
    static bool cached_state = true;
    static long last_check_tick = 0;
    long now = current_tick;

    /* Skip sysfs polling completely when screen is off and audio is idle */
    extern bool y1_is_screen_sleeping(void);
    extern bool y1_playback_active(void);
    if (y1_is_screen_sleeping() && !y1_playback_active() && last_check_tick != 0)
        return cached_state;

    /* Check switch state at most twice per second when active, or every 2s when screen is sleeping */
    long interval = y1_is_screen_sleeping() ? (2 * HZ) : (HZ / 2);
    if (last_check_tick != 0 && TIME_BEFORE(now, last_check_tick + interval))
        return cached_state;

    last_check_tick = now;
    cached_state = y1_jack_is_inserted();
    return cached_state;
}

void y1_set_touch_scanning(bool enabled)
{
    if (!enabled)
    {
        extern void button_clear_stuck_bitmap(void);
        button_clear_stuck_bitmap();
    }
    y1_input_set_touch_scanning(enabled);
}
