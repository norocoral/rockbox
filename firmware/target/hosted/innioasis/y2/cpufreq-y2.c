/*
 * Innioasis Y2 (Reborn / Y2Linux) CPU frequency management
 * Y2Linux manages DVFS in kernel/y2-platform; we expose Rockbox's hooks cleanly.
 */
#define RB_FILESYSTEM_OS
#include <stdbool.h>
#include <stdint.h>
#include "config.h"
#include "cpufreq-y1.h"

static int current_perf_mode = 1;

void y1_cpufreq_init(void)
{
}

void y1_cpufreq_boost(bool boost)
{
    (void)boost;
}

void y1_cpufreq_set_mode(int mode)
{
    current_perf_mode = mode;
}

int y1_cpufreq_get_mode(void)
{
    return current_perf_mode;
}

void y1_cpufreq_tick(void)
{
}

void y1_cpufreq_update_audio(bool playing)
{
    (void)playing;
}
