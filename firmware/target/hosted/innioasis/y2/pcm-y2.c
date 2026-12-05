/*
 * Innioasis Y2 (Reborn / Y2Linux) ALSA PCM Audio Backend
 * Dynamically loads libasound.so.2 at runtime via dlopen() so there is no
 * build-time ALSA header/library dependency in the cross-compile host.
 * Supports both wired DAC/speaker ("default" / "plughw:0,0") and BlueALSA
 * ("bluealsa:DEV=<MAC>,PROFILE=a2dp") when a Bluetooth headset is active.
 */
#define RB_FILESYSTEM_OS
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "system.h"
#include "pcm.h"
#include "pcm-internal.h"
#include "pcm_sink.h"
#include "pcm_sampr.h"
#include "audiohw.h"

/* Minimal ALSA ABI definitions (stable in libasound.so.2) */
typedef struct _snd_pcm snd_pcm_t;
typedef struct _snd_pcm_hw_params snd_pcm_hw_params_t;
typedef unsigned long snd_pcm_uframes_t;
typedef long snd_pcm_sframes_t;

#define SND_PCM_STREAM_PLAYBACK 0
#define SND_PCM_ACCESS_RW_INTERLEAVED 3
#define SND_PCM_FORMAT_S16_LE 2

typedef int (*fn_snd_pcm_open)(snd_pcm_t **, const char *, int, int);
typedef int (*fn_snd_pcm_close)(snd_pcm_t *);
typedef int (*fn_snd_pcm_set_params)(snd_pcm_t *, int, int, unsigned int, unsigned int, int, unsigned int);
typedef int (*fn_snd_pcm_prepare)(snd_pcm_t *);
typedef int (*fn_snd_pcm_drop)(snd_pcm_t *);
typedef snd_pcm_sframes_t (*fn_snd_pcm_writei)(snd_pcm_t *, const void *, snd_pcm_uframes_t);
typedef int (*fn_snd_pcm_recover)(snd_pcm_t *, int, int);

static void *alsa_lib = NULL;
static fn_snd_pcm_open p_snd_pcm_open = NULL;
static fn_snd_pcm_close p_snd_pcm_close = NULL;
static fn_snd_pcm_set_params p_snd_pcm_set_params = NULL;
static fn_snd_pcm_prepare p_snd_pcm_prepare = NULL;
static fn_snd_pcm_drop p_snd_pcm_drop = NULL;
static fn_snd_pcm_writei p_snd_pcm_writei = NULL;
static fn_snd_pcm_recover p_snd_pcm_recover = NULL;

static snd_pcm_t *pcm_handle = NULL;
static pthread_t pcm_thread;
static pthread_mutex_t pcm_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile bool pcm_thread_running = false;
static volatile bool y2_pcm_playing = false;
static volatile int pcm_lock_count = 0;
static unsigned int pcm_rate = 44100;
static char active_bt_mac[32] = "";

void y2_pcm_set_bt_device(const char *mac)
{
    pthread_mutex_lock(&pcm_lock);
    if (mac && mac[0])
        snprintf(active_bt_mac, sizeof(active_bt_mac), "%s", mac);
    else
        active_bt_mac[0] = '\0';
    if (pcm_handle && p_snd_pcm_close) {
        p_snd_pcm_close(pcm_handle);
        pcm_handle = NULL;
    }
    pthread_mutex_unlock(&pcm_lock);
}

static bool load_alsa(void)
{
    if (alsa_lib)
        return true;
    alsa_lib = dlopen("libasound.so.2", RTLD_LAZY);
    if (!alsa_lib)
        alsa_lib = dlopen("libasound.so", RTLD_LAZY);
    if (!alsa_lib)
        return false;

    p_snd_pcm_open = (fn_snd_pcm_open)dlsym(alsa_lib, "snd_pcm_open");
    p_snd_pcm_close = (fn_snd_pcm_close)dlsym(alsa_lib, "snd_pcm_close");
    p_snd_pcm_set_params = (fn_snd_pcm_set_params)dlsym(alsa_lib, "snd_pcm_set_params");
    p_snd_pcm_prepare = (fn_snd_pcm_prepare)dlsym(alsa_lib, "snd_pcm_prepare");
    p_snd_pcm_drop = (fn_snd_pcm_drop)dlsym(alsa_lib, "snd_pcm_drop");
    p_snd_pcm_writei = (fn_snd_pcm_writei)dlsym(alsa_lib, "snd_pcm_writei");
    p_snd_pcm_recover = (fn_snd_pcm_recover)dlsym(alsa_lib, "snd_pcm_recover");

    return p_snd_pcm_open && p_snd_pcm_close && p_snd_pcm_set_params &&
           p_snd_pcm_writei && p_snd_pcm_recover;
}

static bool open_alsa_device(void)
{
    if (pcm_handle)
        return true;
    if (!load_alsa())
        return false;

    char dev[96];
    if (active_bt_mac[0]) {
        snprintf(dev, sizeof(dev), "bluealsa:DEV=%s,PROFILE=a2dp", active_bt_mac);
        if (p_snd_pcm_open(&pcm_handle, dev, SND_PCM_STREAM_PLAYBACK, 0) < 0)
            pcm_handle = NULL;
    }

    if (!pcm_handle) {
        if (p_snd_pcm_open(&pcm_handle, "default", SND_PCM_STREAM_PLAYBACK, 0) < 0) {
            if (p_snd_pcm_open(&pcm_handle, "plughw:0,0", SND_PCM_STREAM_PLAYBACK, 0) < 0) {
                pcm_handle = NULL;
                return false;
            }
        }
    }

    if (p_snd_pcm_set_params(pcm_handle, SND_PCM_FORMAT_S16_LE,
                             SND_PCM_ACCESS_RW_INTERLEAVED,
                             2, pcm_rate, 1, 80000) < 0) {
        p_snd_pcm_close(pcm_handle);
        pcm_handle = NULL;
        return false;
    }
    return true;
}

static void *pcm_playback_loop(void *arg)
{
    (void)arg;
    const void *buf = NULL;
    size_t size = 0;

    while (pcm_thread_running) {
        if (!y2_pcm_playing) {
            usleep(10000);
            continue;
        }

        pthread_mutex_lock(&pcm_lock);
        if (!open_alsa_device()) {
            pthread_mutex_unlock(&pcm_lock);
            usleep(20000);
            continue;
        }

        if (pcm_play_dma_complete_callback(PCM_DMAST_OK, &buf, &size)) {
            if (buf && size >= 4) {
                snd_pcm_uframes_t frames = (snd_pcm_uframes_t)(size / 4);
                snd_pcm_sframes_t written = p_snd_pcm_writei(pcm_handle, buf, frames);
                if (written < 0) {
                    p_snd_pcm_recover(pcm_handle, (int)written, 1);
                }
            }
        } else {
            y2_pcm_playing = false;
        }
        pthread_mutex_unlock(&pcm_lock);
    }
    return NULL;
}

static void sink_dma_init(void)
{
    if (!pcm_thread_running) {
        pcm_thread_running = true;
        pthread_create(&pcm_thread, NULL, pcm_playback_loop, NULL);
    }
}

static void sink_dma_postinit(void)
{
}

static void sink_set_freq(uint16_t freq)
{
    unsigned int new_rate = (unsigned int)hw_freq_sampr[freq];
    if (new_rate == 0)
        new_rate = 44100;
    pthread_mutex_lock(&pcm_lock);
    if (pcm_rate != new_rate) {
        pcm_rate = new_rate;
        if (pcm_handle && p_snd_pcm_close) {
            p_snd_pcm_close(pcm_handle);
            pcm_handle = NULL;
        }
    }
    pthread_mutex_unlock(&pcm_lock);
}

static void sink_lock(void)
{
    pthread_mutex_lock(&pcm_lock);
    pcm_lock_count++;
}

static void sink_unlock(void)
{
    if (pcm_lock_count > 0)
        pcm_lock_count--;
    pthread_mutex_unlock(&pcm_lock);
}

static void sink_dma_start(const void *addr, size_t size)
{
    (void)addr;
    (void)size;
    y2_pcm_playing = true;
}

static void sink_dma_stop(void)
{
    y2_pcm_playing = false;
    pthread_mutex_lock(&pcm_lock);
    if (pcm_handle && p_snd_pcm_drop)
        p_snd_pcm_drop(pcm_handle);
    pthread_mutex_unlock(&pcm_lock);
}

struct pcm_sink builtin_pcm_sink = {
    .caps = {
        .samprs       = hw_freq_sampr,
        .num_samprs   = HW_NUM_FREQ,
        .default_freq = HW_FREQ_DEFAULT,
    },
    .ops = {
        .init     = sink_dma_init,
        .postinit = sink_dma_postinit,
        .set_freq = sink_set_freq,
        .lock     = sink_lock,
        .unlock   = sink_unlock,
        .play     = sink_dma_start,
        .stop     = sink_dma_stop,
    },
};

void audiohw_set_volume(int vol_l, int vol_r)
{
    (void)vol_l;
    (void)vol_r;
}

void audiohw_close(void)
{
    sink_dma_stop();
    pthread_mutex_lock(&pcm_lock);
    if (pcm_handle && p_snd_pcm_close) {
        p_snd_pcm_close(pcm_handle);
        pcm_handle = NULL;
    }
    pthread_mutex_unlock(&pcm_lock);
}
