/*
 * Innioasis Y2 (Reborn / Y2Linux) Bluetooth Rockbox hooks
 * Delegates to Y2Linux y2-platform / y2-radiod / BlueALSA (no Wi-Fi).
 */
#define RB_FILESYSTEM_OS
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include "config.h"
#include "bt-y1.h"
#include "audio.h"

static volatile bool bt_pending_disconnect = false;
static volatile bool bt_pending_connect = false;

void y1_bt_rockbox_init(void)
{
    y1_bt_init();
}

void y1_bt_audio_disconnect_hook(void)
{
    bt_pending_disconnect = true;
}

void y1_bt_audio_connect_hook(void)
{
    bt_pending_connect = true;
}

void y1_bt_process_pending_audio_events(void)
{
    if (bt_pending_disconnect) {
        bt_pending_disconnect = false;
        if (audio_status() & AUDIO_STATUS_PLAY)
            audio_pause();
    }
    if (bt_pending_connect) {
        bt_pending_connect = false;
    }
}
