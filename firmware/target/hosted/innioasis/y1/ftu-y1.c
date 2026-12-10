/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 Innioasis Y1
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 ****************************************************************************/

#define RB_FILESYSTEM_OS
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#include "config.h"
#include "y1-log.h"

#define Y1_RB_CONFIG_PATH "/mnt/sdcard/.rockbox/config.cfg"
#define Y1_RB_CONFIG_TMP  "/mnt/sdcard/.rockbox/config.cfg.tmp"
#define Y1_FTU_MAX_OVERRIDES 256

struct cfg_override {
    char key[128];
    char line[512];
    bool written;
};

static void trim_whitespace(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

static bool extract_cfg_key(const char *line, char *out_key, size_t out_sz)
{
    const char *p = line;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p == '\0' || *p == '#' || *p == '\r' || *p == '\n')
        return false;
    const char *colon = strchr(p, ':');
    if (!colon || colon == p)
        return false;
    size_t len = (size_t)(colon - p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t'))
        len--;
    if (len == 0 || len >= out_sz)
        return false;
    memcpy(out_key, p, len);
    out_key[len] = '\0';
    return true;
}

static void merge_rockbox_cfg_file(const char *src_path)
{
    FILE *sf = fopen(src_path, "r");
    if (!sf)
        return;

    struct cfg_override *ovs = calloc(Y1_FTU_MAX_OVERRIDES, sizeof(*ovs));
    if (!ovs) {
        fclose(sf);
        return;
    }

    int ov_count = 0;
    char buf[512];
    while (fgets(buf, sizeof(buf), sf) && ov_count < Y1_FTU_MAX_OVERRIDES) {
        trim_whitespace(buf);
        if (buf[0] == '\0' || buf[0] == '#')
            continue;
        char key[128];
        if (!extract_cfg_key(buf, key, sizeof(key)))
            continue;
        /* Deduplicate within incoming file (later line wins) */
        int found = -1;
        for (int i = 0; i < ov_count; i++) {
            if (strcasecmp(ovs[i].key, key) == 0) {
                found = i;
                break;
            }
        }
        int idx = (found >= 0) ? found : ov_count++;
        snprintf(ovs[idx].key, sizeof(ovs[idx].key), "%s", key);
        snprintf(ovs[idx].line, sizeof(ovs[idx].line), "%s", buf);
        ovs[idx].written = false;
    }
    fclose(sf);

    if (ov_count == 0) {
        free(ovs);
        return;
    }

    mkdir("/mnt/sdcard/.rockbox", 0777);
    FILE *out = fopen(Y1_RB_CONFIG_TMP, "w");
    if (!out) {
        free(ovs);
        return;
    }

    FILE *cur = fopen(Y1_RB_CONFIG_PATH, "r");
    if (cur) {
        while (fgets(buf, sizeof(buf), cur)) {
            char key[128];
            if (extract_cfg_key(buf, key, sizeof(key))) {
                int match = -1;
                for (int i = 0; i < ov_count; i++) {
                    if (strcasecmp(ovs[i].key, key) == 0) {
                        match = i;
                        break;
                    }
                }
                if (match >= 0) {
                    if (!ovs[match].written) {
                        fprintf(out, "%s\n", ovs[match].line);
                        ovs[match].written = true;
                    }
                    continue;
                }
            }
            fputs(buf, out);
        }
        fclose(cur);
    } else {
        fprintf(out, "# .cfg file created by rockbox\n");
    }

    for (int i = 0; i < ov_count; i++) {
        if (!ovs[i].written) {
            fprintf(out, "%s\n", ovs[i].line);
            ovs[i].written = true;
        }
    }

    fflush(out);
    fsync(fileno(out));
    fclose(out);
    rename(Y1_RB_CONFIG_TMP, Y1_RB_CONFIG_PATH);

    y1_logf("[ftu-y1] Merged %d Rockbox settings from %s into config.cfg\n", ov_count, src_path);
    free(ovs);
}

static const char *find_unzip_bin(void)
{
    if (access("/bin/busybox", X_OK) == 0)
        return "/bin/busybox unzip";
    if (access("/usr/bin/unzip", X_OK) == 0)
        return "/usr/bin/unzip";
    return "unzip";
}

static void apply_theme_zip(const char *zip_path)
{
    const char *unzip_cmd = find_unzip_bin();
    const char *bb = (access("/bin/busybox", X_OK) == 0) ? "/bin/busybox " : "";
    char cmd[768];
    const char *tmp_dir = "/tmp/rb_ftu_theme";

    snprintf(cmd, sizeof(cmd), "%srm -rf %s && %smkdir -p %s", bb, tmp_dir, bb, tmp_dir);
    (void)!system(cmd);
    snprintf(cmd, sizeof(cmd), "%s -o \"%s\" -d %s >/dev/null 2>&1", unzip_cmd, zip_path, tmp_dir);
    if (system(cmd) != 0) {
        y1_logf("[ftu-y1] Failed to unzip theme: %s\n", zip_path);
        snprintf(cmd, sizeof(cmd), "%srm -rf %s", bb, tmp_dir);
        (void)!system(cmd);
        return;
    }

    mkdir("/mnt/sdcard/.rockbox", 0777);
    struct stat st;
    if (stat("/tmp/rb_ftu_theme/.rockbox", &st) == 0 && S_ISDIR(st.st_mode)) {
        snprintf(cmd, sizeof(cmd), "%scp -rf %s/.rockbox/. /mnt/sdcard/.rockbox/", bb, tmp_dir);
    } else {
        snprintf(cmd, sizeof(cmd), "%scp -rf %s/. /mnt/sdcard/.rockbox/", bb, tmp_dir);
    }
    (void)!system(cmd);
    snprintf(cmd, sizeof(cmd), "%srm -rf %s", bb, tmp_dir);
    (void)!system(cmd);
    y1_logf("[ftu-y1] Installed Rockbox theme from %s\n", zip_path);
}

static void process_rockbox_ftu_root(const char *rb_root)
{
    char theme_dir[256];
    char setting_dir[256];
    snprintf(theme_dir, sizeof(theme_dir), "%s/Theme", rb_root);
    snprintf(setting_dir, sizeof(setting_dir), "%s/Setting", rb_root);

    /* Item 10: User uploaded Rockbox theme ZIP(s) */
    DIR *td = opendir(theme_dir);
    if (td) {
        struct dirent *de;
        while ((de = readdir(td)) != NULL) {
            if (de->d_name[0] == '.')
                continue;
            size_t len = strlen(de->d_name);
            if (len > 4 && strcasecmp(de->d_name + len - 4, ".zip") == 0) {
                char full[512];
                snprintf(full, sizeof(full), "%s/%s", theme_dir, de->d_name);
                apply_theme_zip(full);
                unlink(full);
            }
        }
        closedir(td);
        rmdir(theme_dir);
    }

    /* Item 11: User preferences for Rockbox (plain-text cfg merge) */
    DIR *sd = opendir(setting_dir);
    if (sd) {
        struct dirent *de;
        while ((de = readdir(sd)) != NULL) {
            if (de->d_name[0] == '.')
                continue;
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", setting_dir, de->d_name);
            struct stat st;
            if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
                merge_rockbox_cfg_file(full);
                unlink(full);
            }
        }
        closedir(sd);
        rmdir(setting_dir);
    }

    rmdir(rb_root);
}

void y1_rockbox_apply_ftu_setup(void)
{
    static const char *roots[] = {
        "/mnt/sdcard/Rockbox",
        "/mnt/sdcard/drag_to_device/Rockbox",
        NULL
    };
    for (int i = 0; roots[i]; i++) {
        struct stat st;
        if (stat(roots[i], &st) == 0 && S_ISDIR(st.st_mode))
            process_rockbox_ftu_root(roots[i]);
    }
}
