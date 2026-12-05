/*
 * Innioasis Y2 (Reborn / Y2Linux) USB integration via y2-platform
 */
#define RB_FILESYSTEM_OS
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "config.h"
#include "usb.h"
#include "usb-y1.h"

static int usb_mode = 0;
static bool usb_connected = false;

static bool read_usb_presence(void)
{
    FILE *f = fopen("/sys/class/power_supply/y2-usb-presence/online", "r");
    if (!f)
        return false;
    int val = 0;
    if (fscanf(f, "%d", &val) != 1)
        val = 0;
    fclose(f);
    return val != 0;
}

void y1_usb_init(void)
{
    usb_connected = read_usb_presence();
}

int usb_detect(void)
{
    usb_connected = read_usb_presence();
    return usb_connected ? USB_INSERTED : USB_EXTRACTED;
}

void y1_usb_set_mode(int mode)
{
    usb_mode = mode;
}

int y1_usb_get_mode(void)
{
    return usb_mode;
}

void y1_usb_enable_mtp(bool enable)
{
    if (enable)
        (void)system("/usr/sbin/y2-platform transfer start >/dev/null 2>&1 &");
    else
        (void)system("/usr/sbin/y2-platform transfer stop >/dev/null 2>&1 &");
}

void y1_usb_tick(void)
{
}

void usb_init_device(void)
{
    y1_usb_init();
}

void usb_enable(bool on)
{
    y1_usb_enable_mtp(on);
}

int disk_mount_all(void)
{
    return 1;
}

int disk_unmount_all(void)
{
    return 0;
}

void y1_usb_set_ipod_mode(bool en) { (void)en; }
bool y1_usb_get_ipod_mode(void) { return false; }
bool y1_usb_is_storage_attached(void) { return false; }
bool y1_usb_is_converting(char *status_buf, size_t buf_sz) { (void)status_buf; (void)buf_sz; return false; }
bool y1_usb_check_host_ejected(void) { return false; }
void y1_usb_eject_to_charge_only(void) {}
bool y1_usb_take_tc_reload_needed(void) { return false; }
bool y1_is_charge_only_mode(void) { return false; }
