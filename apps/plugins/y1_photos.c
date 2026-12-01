/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Innioasis Y1 Photos Viewer Plugin (y1_photos.c)
 *
 * Features:
 * - Views iTunes-synced Photos (/Photos/Photo Database + Thumbs/F*.ithmb)
 *   and local image files from /Photos (or configured Photo Directory)
 * - Uses active Rockbox theme styling & status bar (viewportmanager)
 * - Integrates with Main Menu ("Photos") and Settings ("Photos")
 * - Supports Fit/Fill scaling, Slideshow timer, and Status Bar toggle
 ****************************************************************************/
#include "plugin.h"
#include <stdlib.h>
#include <string.h>

#define MAX_PHOTOS 1024

struct y1_photo_info_abi {
    uint32_t photo_id;
    uint16_t width;
    uint16_t height;
    uint32_t timestamp;
    char     name[64];
};

struct photo_entry {
    bool is_ipod;
    int  ipod_idx;
    char path[MAX_PATH];
    char name[96];
};

static struct photo_entry g_photos[MAX_PHOTOS];
static int g_photo_count = 0;

static bool is_supported_photo_file(const char *name)
{
    if (!name || name[0] == '.') return false;
    const char *dot = rb->strrchr(name, '.');
    if (!dot) return false;
    return (rb->strcasecmp(dot, ".jpg") == 0 ||
            rb->strcasecmp(dot, ".jpeg") == 0 ||
            rb->strcasecmp(dot, ".bmp") == 0);
}

static const char *get_configured_photo_dir(void)
{
    if (rb->global_settings->y1_photo_dir[0])
        return rb->global_settings->y1_photo_dir;
    return "/Photos";
}

static void scan_photo_dir_recursive(const char *dir_path, int depth)
{
    if (depth > 3 || g_photo_count >= MAX_PHOTOS)
        return;

    DIR *dir = rb->opendir(dir_path);
    if (!dir)
        return;

    struct dirent *entry;
    while ((entry = rb->readdir(dir)) != NULL && g_photo_count < MAX_PHOTOS) {
        const char *name = entry->d_name;
        if (name[0] == '.') continue;
        if (rb->strcasecmp(name, "Thumbs") == 0) continue;

        char full[MAX_PATH];
        if (rb->strcmp(dir_path, "/") == 0)
            rb->snprintf(full, sizeof(full), "/%s", name);
        else
            rb->snprintf(full, sizeof(full), "%s/%s", dir_path, name);

        struct dirinfo info = rb->dir_get_info(dir, entry);
        if (info.attribute & ATTR_DIRECTORY) {
            scan_photo_dir_recursive(full, depth + 1);
        } else if (is_supported_photo_file(name)) {
            struct photo_entry *pe = &g_photos[g_photo_count++];
            pe->is_ipod = false;
            pe->ipod_idx = -1;
            rb->strlcpy(pe->path, full, sizeof(pe->path));
            rb->strlcpy(pe->name, name, sizeof(pe->name));
        }
    }
    rb->closedir(dir);
}

static void scan_all_photos(bool include_local, bool include_ipod)
{
    g_photo_count = 0;

    if (include_ipod) {
#if defined(INNIOASIS_Y1)
        int ipod_cnt = rb->y1_ipod_photo_count();
        for (int i = 0; i < ipod_cnt && g_photo_count < MAX_PHOTOS; i++) {
            struct y1_photo_info_abi pi;
            if (rb->y1_ipod_photo_get_info(i, &pi)) {
                struct photo_entry *pe = &g_photos[g_photo_count++];
                pe->is_ipod = true;
                pe->ipod_idx = i;
                pe->path[0] = '\0';
                rb->strlcpy(pe->name, pi.name[0] ? pi.name : "iTunes Photo", sizeof(pe->name));
            }
        }
#endif
    }

    if (include_local) {
        const char *pdir = get_configured_photo_dir();
        scan_photo_dir_recursive(pdir, 0);
        if (rb->strcasecmp(pdir, "/Photos") != 0)
            scan_photo_dir_recursive("/Photos", 0);
        scan_photo_dir_recursive("/iPod_Control/Photos", 0);
    }
}

/* =========================================================================
 * Scaled RGB565 Blitter with Zoom & Pan into Rockbox Theme Viewport
 * ========================================================================= */
static fb_data g_view_buf[LCD_WIDTH * LCD_HEIGHT];
static uint16_t *g_cur_photo_rgb = NULL;
static int g_cur_photo_w = 0;
static int g_cur_photo_h = 0;
static int g_cur_photo_idx = -1;
static bool g_cur_photo_owned = false;

static void free_cur_photo(void)
{
    if (g_cur_photo_owned && g_cur_photo_rgb)
        free(g_cur_photo_rgb);
    g_cur_photo_rgb = NULL;
    g_cur_photo_w = 0;
    g_cur_photo_h = 0;
    g_cur_photo_idx = -1;
    g_cur_photo_owned = false;
}

static bool load_photo_entry_rgb565(int idx, const struct photo_entry *pe)
{
    if (idx == g_cur_photo_idx && g_cur_photo_rgb && g_cur_photo_w > 0 && g_cur_photo_h > 0)
        return true;

    free_cur_photo();
    if (!pe)
        return false;

    if (pe->is_ipod) {
#if defined(INNIOASIS_Y1)
        uint16_t *rgb = NULL;
        int sw = 0, sh = 0;
        if (!rb->y1_ipod_photo_load_rgb565(pe->ipod_idx, &rgb, &sw, &sh) || !rgb)
            return false;
        g_cur_photo_rgb = rgb;
        g_cur_photo_w = sw;
        g_cur_photo_h = sh;
        g_cur_photo_idx = idx;
        g_cur_photo_owned = true;
        return true;
#else
        return false;
#endif
    }

    size_t buf_sz = 0;
    unsigned char *pbuf = (unsigned char *)rb->plugin_get_buffer(&buf_sz);
    if (!pbuf || buf_sz < 64 * 1024)
        return false;

    struct bitmap bm;
    memset(&bm, 0, sizeof(bm));
    bm.data = pbuf;
    bm.width = LCD_WIDTH * 2;
    bm.height = LCD_HEIGHT * 2;

    const char *dot = rb->strrchr(pe->path, '.');
    int fmt = FORMAT_NATIVE | FORMAT_RESIZE | FORMAT_KEEP_ASPECT;
    int rc = -1;
#ifdef HAVE_JPEG
    if (dot && (rb->strcasecmp(dot, ".jpg") == 0 || rb->strcasecmp(dot, ".jpeg") == 0))
        rc = rb->read_jpeg_file(pe->path, &bm, (int)buf_sz, fmt, NULL);
    else
#endif
        rc = rb->read_bmp_file(pe->path, &bm, (int)buf_sz, fmt, NULL);

    if (rc <= 0 || bm.width <= 0 || bm.height <= 0)
        return false;

    g_cur_photo_rgb = (uint16_t *)bm.data;
    g_cur_photo_w = bm.width;
    g_cur_photo_h = bm.height;
    g_cur_photo_idx = idx;
    g_cur_photo_owned = false;
    return true;
}

static void blit_rgb565_to_viewport(const uint16_t *src, int sw, int sh,
                                    const struct viewport *vp, int scale_mode,
                                    int zoom_pct, int pan_x, int pan_y)
{
    if (!src || sw <= 0 || sh <= 0 || !vp)
        return;

    int vw = vp->width;
    int vh = vp->height;
    if (vw <= 0 || vh <= 0) return;

    int base_w, base_h;
    if (scale_mode == 1) { /* Fill */
        if ((int64_t)sw * vh > (int64_t)vw * sh) {
            base_h = vh;
            base_w = (int)(((int64_t)sw * vh) / sh);
        } else {
            base_w = vw;
            base_h = (int)(((int64_t)sh * vw) / sw);
        }
    } else { /* Fit */
        if ((int64_t)sw * vh > (int64_t)vw * sh) {
            base_w = vw;
            base_h = (int)(((int64_t)sh * vw) / sw);
        } else {
            base_h = vh;
            base_w = (int)(((int64_t)sw * vh) / sh);
        }
    }
    int dst_w = (base_w * zoom_pct) / 100;
    int dst_h = (base_h * zoom_pct) / 100;
    if (dst_w < 1) dst_w = 1;
    if (dst_h < 1) dst_h = 1;

    int off_x = (vw - dst_w) / 2 - pan_x;
    int off_y = (vh - dst_h) / 2 - pan_y;

    int draw_x0 = off_x < 0 ? 0 : off_x;
    int draw_y0 = off_y < 0 ? 0 : off_y;
    int draw_x1 = (off_x + dst_w > vw) ? vw : (off_x + dst_w);
    int draw_y1 = (off_y + dst_h > vh) ? vh : (off_y + dst_h);
    int bw = draw_x1 - draw_x0;
    int bh = draw_y1 - draw_y0;
    if (bw <= 0 || bh <= 0) return;

    for (int y = 0; y < bh; y++) {
        int sy = (int)(((int64_t)(draw_y0 + y - off_y) * sh) / dst_h);
        if (sy < 0) sy = 0;
        if (sy >= sh) sy = sh - 1;
        const uint16_t *srow = src + sy * sw;
        fb_data *drow = g_view_buf + y * bw;
        for (int x = 0; x < bw; x++) {
            int sx = (int)(((int64_t)(draw_x0 + x - off_x) * sw) / dst_w);
            if (sx < 0) sx = 0;
            if (sx >= sw) sx = sw - 1;
            drow[x] = (fb_data)srow[sx];
        }
    }

    rb->lcd_set_viewport((struct viewport *)vp);
    rb->screens[SCREEN_MAIN]->clear_viewport();
    rb->lcd_bitmap(g_view_buf, draw_x0, draw_y0, bw, bh);
    rb->screens[SCREEN_MAIN]->update_viewport();
}

static void clamp_pan(int *pan_x, int *pan_y, const struct viewport *vp,
                      int sw, int sh, int scale_mode, int zoom_pct)
{
    if (!vp || sw <= 0 || sh <= 0) { *pan_x = 0; *pan_y = 0; return; }
    int vw = vp->width, vh = vp->height;
    int base_w, base_h;
    if (scale_mode == 1) {
        if ((int64_t)sw * vh > (int64_t)vw * sh) { base_h = vh; base_w = (int)(((int64_t)sw * vh) / sh); }
        else { base_w = vw; base_h = (int)(((int64_t)sh * vw) / sw); }
    } else {
        if ((int64_t)sw * vh > (int64_t)vw * sh) { base_w = vw; base_h = (int)(((int64_t)sh * vw) / sw); }
        else { base_h = vh; base_w = (int)(((int64_t)sw * vh) / sh); }
    }
    int max_x = ((base_w * zoom_pct) / 100 - vw) / 2;
    int max_y = ((base_h * zoom_pct) / 100 - vh) / 2;
    if (max_x < 0) max_x = 0;
    if (max_y < 0) max_y = 0;
    if (*pan_x > max_x) *pan_x = max_x;
    if (*pan_x < -max_x) *pan_x = -max_x;
    if (*pan_y > max_y) *pan_y = max_y;
    if (*pan_y < -max_y) *pan_y = -max_y;
}

static void view_photos_loop(int start_idx)
{
    if (g_photo_count <= 0) {
        rb->splash(HZ, ID2P(LANG_Y1_PHOTOS_EMPTY));
        return;
    }

    int idx = start_idx;
    if (idx < 0 || idx >= g_photo_count) idx = 0;

    bool show_sb = rb->global_settings->y1_photo_show_statusbar;
    int scale_mode = rb->global_settings->y1_photo_scale;
    int slide_sec = rb->global_settings->y1_photo_slideshow;
    bool slideshow_on = (slide_sec > 0);
    int zoom_pct = 100;
    int pan_x = 0, pan_y = 0;
    bool pan_mode = false;
    long last_slide_tick = *rb->current_tick;
    bool need_redraw = true;

    struct viewport vp;
    while (1) {
        if (need_redraw) {
            rb->viewportmanager_theme_enable(SCREEN_MAIN, show_sb, &vp);
            if (show_sb) {
                char title_buf[128];
                if (pan_mode)
                    rb->snprintf(title_buf, sizeof(title_buf), "[PAN %d%%] %s (%d/%d)",
                                 zoom_pct, g_photos[idx].name, idx + 1, g_photo_count);
                else if (zoom_pct > 100)
                    rb->snprintf(title_buf, sizeof(title_buf), "[%d%%] %s (%d/%d)",
                                 zoom_pct, g_photos[idx].name, idx + 1, g_photo_count);
                else
                    rb->snprintf(title_buf, sizeof(title_buf), "%s (%d/%d)",
                                 g_photos[idx].name, idx + 1, g_photo_count);
                rb->sb_set_title_text(title_buf, Icon_Folder, SCREEN_MAIN);
                rb->send_event(GUI_EVENT_ACTIONUPDATE, NULL);
            } else {
                rb->viewport_set_fullscreen(&vp, SCREEN_MAIN);
            }
            if (load_photo_entry_rgb565(idx, &g_photos[idx])) {
                clamp_pan(&pan_x, &pan_y, &vp, g_cur_photo_w, g_cur_photo_h, scale_mode, zoom_pct);
                blit_rgb565_to_viewport(g_cur_photo_rgb, g_cur_photo_w, g_cur_photo_h,
                                        &vp, scale_mode, zoom_pct, pan_x, pan_y);
            } else {
                rb->lcd_set_viewport(&vp);
                rb->screens[SCREEN_MAIN]->clear_viewport();
                rb->lcd_puts(0, 1, rb->str(LANG_Y1_PHOTOS_LOAD_ERR));
                rb->screens[SCREEN_MAIN]->update_viewport();
            }
            need_redraw = false;
            last_slide_tick = *rb->current_tick;
        }

        int btn = rb->button_get_w_tmo(HZ / 4);
        if (btn == BUTTON_NONE) {
            if (!pan_mode && slideshow_on && slide_sec > 0 && g_photo_count > 1 &&
                TIME_AFTER(*rb->current_tick, last_slide_tick + (long)slide_sec * HZ)) {
                idx = (idx + 1) % g_photo_count;
                zoom_pct = 100;
                pan_x = 0;
                pan_y = 0;
                need_redraw = true;
            }
            continue;
        }

        /* Scroll wheel ALWAYS zooms in/out (100%..400%) */
        if (btn == BUTTON_SCROLL_FWD) {
            if (zoom_pct < 400) {
                zoom_pct += 25;
                need_redraw = true;
            }
            continue;
        } else if (btn == BUTTON_SCROLL_BACK) {
            if (zoom_pct > 100) {
                zoom_pct -= 25;
                if (zoom_pct <= 100) {
                    zoom_pct = 100;
                    pan_x = 0;
                    pan_y = 0;
                    pan_mode = false;
                }
                need_redraw = true;
            }
            continue;
        }

        /* Select toggles Pan Mode */
        if (btn == BUTTON_SELECT) {
            pan_mode = !pan_mode;
            need_redraw = true;
            continue;
        }

        if (pan_mode) {
            const int step = 36;
            if (btn == BUTTON_MENU || btn == (BUTTON_MENU | BUTTON_REPEAT)) {
                pan_y -= step;
                need_redraw = true;
            } else if (btn == BUTTON_PLAY || btn == (BUTTON_PLAY | BUTTON_REPEAT)) {
                pan_y += step;
                need_redraw = true;
            } else if (btn == BUTTON_LEFT || btn == (BUTTON_LEFT | BUTTON_REPEAT)) {
                pan_x -= step;
                need_redraw = true;
            } else if (btn == BUTTON_RIGHT || btn == (BUTTON_RIGHT | BUTTON_REPEAT)) {
                pan_x += step;
                need_redraw = true;
            }
            continue;
        }

        if (btn == BUTTON_MENU || btn == (BUTTON_MENU | BUTTON_REL)) {
            break;
        } else if (btn == BUTTON_RIGHT) {
            idx = (idx + 1) % g_photo_count;
            zoom_pct = 100;
            pan_x = 0;
            pan_y = 0;
            need_redraw = true;
        } else if (btn == BUTTON_LEFT) {
            idx = (idx + g_photo_count - 1) % g_photo_count;
            zoom_pct = 100;
            pan_x = 0;
            pan_y = 0;
            need_redraw = true;
        } else if (btn == BUTTON_PLAY) {
            if (slide_sec <= 0) slide_sec = 5;
            slideshow_on = !slideshow_on;
            last_slide_tick = *rb->current_tick;
            rb->splash(HZ / 2, slideshow_on ? ID2P(LANG_ON) : ID2P(LANG_OFF));
            need_redraw = true;
        }
    }

    free_cur_photo();
    rb->viewportmanager_theme_undo(SCREEN_MAIN, false);
}

/* =========================================================================
 * Theme-Styled List & Settings Menus (Native Rockbox do_menu + Status Bar)
 * ========================================================================= */
static void run_photo_settings_menu(void);
static void init_photo_menus(void);

static bool photo_browse_show_item(char *name, int attr, struct tree_context *tc)
{
    (void)tc;
    if (attr & ATTR_DIRECTORY) return true;
    return is_supported_photo_file(name);
}

#define MAX_FOLDER_ITEMS 64
struct photo_folder_state {
    char current_dir[MAX_PATH];
    char names[MAX_FOLDER_ITEMS][128];
    int  count;
};

static void populate_photo_folders(struct photo_folder_state *st)
{
    st->count = 0;
    rb->strlcpy(st->names[st->count++], rb->str(LANG_Y1_USE_THIS_DIR), sizeof(st->names[0]));
    if (rb->strcmp(st->current_dir, "/") != 0 && st->count < MAX_FOLDER_ITEMS)
        rb->strlcpy(st->names[st->count++], "..", sizeof(st->names[0]));

    DIR *dir = rb->opendir(st->current_dir);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = rb->readdir(dir)) != NULL && st->count < MAX_FOLDER_ITEMS) {
        if (entry->d_name[0] == '.') continue;
        struct dirinfo info = rb->dir_get_info(dir, entry);
        if (info.attribute & ATTR_DIRECTORY)
            rb->strlcpy(st->names[st->count++], entry->d_name, sizeof(st->names[0]));
    }
    rb->closedir(dir);
}

static char *photo_folder_get_name(int selected_item, void *data,
                                   char *buffer, size_t buffer_len)
{
    struct photo_folder_state *st = (struct photo_folder_state *)data;
    if (!st) return "";
    if (selected_item < 0) {
        rb->strlcpy(buffer, st->current_dir, buffer_len);
        return buffer;
    }
    if (selected_item >= st->count) return "";
    rb->strlcpy(buffer, st->names[selected_item], buffer_len);
    return buffer;
}

static void run_photo_dir_selector(void)
{
    static struct photo_folder_state st;
    const char *start = get_configured_photo_dir();
    if (!rb->dir_exists(start)) start = "/";
    rb->strlcpy(st.current_dir, start, sizeof(st.current_dir));

    while (1) {
        populate_photo_folders(&st);
        struct menu_get_name_and_icon dyn = {
            .menu_callback      = NULL,
            .list_get_name      = photo_folder_get_name,
            .list_speak_item    = NULL,
            .list_get_name_data = &st,
            .icon_id            = Icon_Folder,
        };
        struct menu_item_ex menu = {
            .flags = MT_RETURN_ID | MENU_DYNAMIC_DESC | MENU_ITEM_COUNT(st.count),
            .strings = NULL,
            .menu_get_name_and_icon = &dyn,
        };
        int sel = 0;
        int res = rb->do_menu(&menu, &sel, NULL, false);
        if (res < 0 || res >= st.count ||
            res == GO_TO_PREVIOUS || res == GO_TO_ROOT || res == MENU_ATTACHED_USB)
            break;
        if (res == 0) {
            rb->strlcpy(rb->global_settings->y1_photo_dir, st.current_dir,
                        sizeof(rb->global_settings->y1_photo_dir));
            rb->settings_save();
            rb->splashf(HZ, "%s: %s", rb->str(LANG_Y1_PHOTO_DIR), st.current_dir);
            break;
        } else if (rb->strcmp(st.names[res], "..") == 0) {
            char *sl = rb->strrchr(st.current_dir, '/');
            if (sl && sl > st.current_dir) *sl = '\0';
            else rb->strlcpy(st.current_dir, "/", sizeof(st.current_dir));
        } else {
            char next_dir[MAX_PATH];
            if (rb->strcmp(st.current_dir, "/") == 0)
                rb->snprintf(next_dir, sizeof(next_dir), "/%s", st.names[res]);
            else
                rb->snprintf(next_dir, sizeof(next_dir), "%s/%s", st.current_dir, st.names[res]);
            rb->strlcpy(st.current_dir, next_dir, sizeof(st.current_dir));
        }
    }
}

static char *photo_list_get_name(int selected_item, void *data,
                                 char *buffer, size_t buffer_len)
{
    const char *title = (const char *)data;
    if (selected_item < 0) {
        rb->strlcpy(buffer, title ? title : (const char *)rb->str(LANG_Y1_PHOTOS), buffer_len);
        return buffer;
    }
    if (selected_item >= g_photo_count) return "";
    rb->strlcpy(buffer, g_photos[selected_item].name, buffer_len);
    return buffer;
}

static void browse_photo_list(const char *title, bool include_local, bool include_ipod)
{
    scan_all_photos(include_local, include_ipod);
    if (g_photo_count <= 0) {
        rb->splash(HZ, ID2P(LANG_Y1_PHOTOS_EMPTY));
        return;
    }

    int count = g_photo_count;
    struct menu_get_name_and_icon dyn = {
        .menu_callback      = NULL,
        .list_get_name      = photo_list_get_name,
        .list_speak_item    = NULL,
        .list_get_name_data = (void *)title,
        .icon_id            = Icon_Folder,
    };
    struct menu_item_ex menu = {
        .flags = MT_RETURN_ID | MENU_DYNAMIC_DESC | MENU_ITEM_COUNT(count),
        .strings = NULL,
        .menu_get_name_and_icon = &dyn,
    };

    int selected = 0;
    while (1) {
        int res = rb->do_menu(&menu, &selected, NULL, false);
        if (res < 0 || res >= g_photo_count ||
            res == GO_TO_PREVIOUS || res == GO_TO_ROOT || res == MENU_ATTACHED_USB)
            break;
        view_photos_loop(res);
    }
}

static int menu_act_photo_select_dir(void)
{
    run_photo_dir_selector();
    return 0;
}

static char *menu_get_photo_dir_name(int selected_item, void *data,
                                     char *buffer, size_t buffer_len)
{
    (void)selected_item;
    (void)data;
    rb->snprintf(buffer, buffer_len, "%s: %s",
                 rb->str(LANG_Y1_PHOTO_DIR), get_configured_photo_dir());
    return buffer;
}

static int photo_settings_cb(int action,
                             const struct menu_item_ex *this_item,
                             struct gui_synclist *this_list)
{
    (void)this_item;
    (void)this_list;
    if (action == ACTION_EXIT_MENUITEM)
        rb->settings_save();
    return action;
}

MENUITEM_FUNCTION_DYNTEXT(ph_set_dir_item, 0, menu_act_photo_select_dir,
                          menu_get_photo_dir_name, NULL, NULL, NULL, Icon_Folder);
static struct menu_item_ex ph_scale_item     = { MT_SETTING, { .variable = NULL }, { photo_settings_cb } };
static struct menu_item_ex ph_slideshow_item = { MT_SETTING, { .variable = NULL }, { photo_settings_cb } };
static struct menu_item_ex ph_statusbar_item = { MT_SETTING, { .variable = NULL }, { photo_settings_cb } };

MAKE_MENU(photo_settings_menu, ID2P(LANG_Y1_PHOTOS),
          photo_settings_cb, Icon_Menu_setting,
          &ph_set_dir_item,
          &ph_scale_item,
          &ph_slideshow_item,
          &ph_statusbar_item);

static void init_photo_menus(void)
{
    ph_scale_item.variable     = &rb->global_settings->y1_photo_scale;
    ph_slideshow_item.variable = &rb->global_settings->y1_photo_slideshow;
    ph_statusbar_item.variable = &rb->global_settings->y1_photo_show_statusbar;
}

static void run_photo_settings_menu(void)
{
    init_photo_menus();
    int selected = 0;
    rb->do_menu(&photo_settings_menu, &selected, NULL, false);
    rb->settings_save();
}

static int root_act_all_photos(void)
{
    browse_photo_list(rb->str(LANG_Y1_ALL_PHOTOS), true, true);
    return 0;
}

static int root_act_itunes_photos(void)
{
    browse_photo_list(rb->str(LANG_Y1_ITUNES_PHOTOS), false, true);
    return 0;
}

static int root_act_browse_photos(void)
{
    const char *start = get_configured_photo_dir();
    if (!rb->dir_exists(start)) start = "/";
    char selected_path[MAX_PATH];
    while (1) {
        selected_path[0] = '\0';
        struct browse_context browse = {
            .dirfilter = SHOW_ALL,
            .flags = BROWSE_SELECTONLY | BROWSE_NO_CONTEXT_MENU | BROWSE_DIRFILTER,
            .title = rb->str(LANG_Y1_BROWSE_PHOTOS),
            .icon = Icon_Folder,
            .root = start,
            .buf = selected_path,
            .bufsize = sizeof(selected_path),
            .callback_show_item = photo_browse_show_item,
        };
        int res = rb->rockbox_browse(&browse);
        if ((browse.flags & BROWSE_SELECTED) && selected_path[0]) {
            g_photo_count = 1;
            g_photos[0].is_ipod = false;
            g_photos[0].ipod_idx = -1;
            rb->strlcpy(g_photos[0].path, selected_path, sizeof(g_photos[0].path));
            const char *sl = rb->strrchr(selected_path, '/');
            rb->strlcpy(g_photos[0].name, sl ? sl + 1 : selected_path, sizeof(g_photos[0].name));
            view_photos_loop(0);
            continue;
        }
        if (res == GO_TO_PREVIOUS || res == GO_TO_ROOT || !selected_path[0])
            break;
    }
    return 0;
}

MENUITEM_FUNCTION(root_all_photos_item, 0, ID2P(LANG_Y1_ALL_PHOTOS),
                  root_act_all_photos, NULL, Icon_Submenu);
MENUITEM_FUNCTION(root_itunes_photos_item, 0, ID2P(LANG_Y1_ITUNES_PHOTOS),
                  root_act_itunes_photos, NULL, Icon_Submenu);
MENUITEM_FUNCTION(root_browse_photos_item, 0, ID2P(LANG_Y1_BROWSE_PHOTOS),
                  root_act_browse_photos, NULL, Icon_Folder);

MAKE_MENU(photos_root_menu, ID2P(LANG_Y1_PHOTOS), NULL, Icon_Submenu_Entered,
          &root_all_photos_item,
          &root_itunes_photos_item,
          &root_browse_photos_item,
          &photo_settings_menu);

enum plugin_status plugin_start(const void *parameter)
{
    init_photo_menus();

    if (!rb->global_settings->y1_photo_dir[0])
        rb->strlcpy(rb->global_settings->y1_photo_dir, "/Photos",
                    sizeof(rb->global_settings->y1_photo_dir));

    const char *arg = (const char *)parameter;
    if (arg && arg[0]) {
        if (rb->strcmp(arg, "--settings") == 0) {
            run_photo_settings_menu();
            return PLUGIN_OK;
        } else if (rb->strcmp(arg, "--select-dir") == 0) {
            run_photo_dir_selector();
            return PLUGIN_OK;
        } else if (arg[0] == '/') {
            g_photo_count = 1;
            g_photos[0].is_ipod = false;
            g_photos[0].ipod_idx = -1;
            rb->strlcpy(g_photos[0].path, arg, sizeof(g_photos[0].path));
            const char *sl = rb->strrchr(arg, '/');
            rb->strlcpy(g_photos[0].name, sl ? sl + 1 : arg, sizeof(g_photos[0].name));
            view_photos_loop(0);
            return PLUGIN_OK;
        }
    }

    int selected = 0;
    rb->do_menu(&photos_root_menu, &selected, NULL, false);
    return PLUGIN_OK;
}
