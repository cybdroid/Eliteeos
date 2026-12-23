/*
 * Panels that open from the system tray: a calendar (click the clock) and the quick settings (click the network or
 * sound icon) with the state of the network, the volume and the keyboard layout.
 */
#include "wm_internal.h"
#include <gfx.h>
#include <sys.h>
#include <dev.h>
#include <audio.h>
#include <net.h>

#define TB_H 52
#define CAL_W 344
#define CAL_H 404
#define QS_W  372
#define QS_H  330

static int tp_kind;                        /* TP_NONE, TP_CAL, TP_QUICK */
static rect_t tp_anchor;
static int cal_off;                        /* months away from the current one */
static int hot = -1;                       /* hovered control */
static bool dragging_volume;
static uint64_t last_tick;

static rect_t panel_rect(void)
{
    int w = tp_kind == TP_CAL ? CAL_W : QS_W, h = tp_kind == TP_CAL ? CAL_H : QS_H;
    return R(wm_screen_w() - w - 12, wm_screen_h() - TB_H - h - 12, w, h);
}

static void dirty_panel(void)
{
    rect_t r = panel_rect();
    wm_dirty(R(r.x - 24, r.y - 20, r.w + 48, r.h + 56));
}

bool tray_panel_active(void) { return tp_kind != TP_NONE; }

void tray_panel_close(void)
{
    if (!tp_kind) return;
    dirty_panel();
    tp_kind = TP_NONE;
    dragging_volume = false;
}

void tray_panel_toggle(int kind, rect_t anchor)
{
    if (tp_kind == kind) { tray_panel_close(); return; }
    if (tp_kind) tray_panel_close();
    tp_kind = kind;
    tp_anchor = anchor;
    cal_off = 0;
    hot = -1;
    dirty_panel();
}

void tray_panel_tick(uint64_t now)
{
    if (!tp_kind || now - last_tick < 1000) return;
    last_tick = now;
    dirty_panel();
}

/* ------------------------------------------------------------------------
 * calendar
 * ---------------------------------------------------------------------- */

static const char *month_name(int m)
{
    static const char *names[] = { N_("January"), N_("February"), N_("March"), N_("April"), N_("May"), N_("June"), N_("July"),
                                   N_("August"), N_("September"), N_("October"), N_("November"), N_("December") };
    return tr(names[(m - 1 + 12) % 12]);
}

static const char *weekday_short(int i)
{
    static const char *names[] = { N_("Mo"), N_("Tu"), N_("We"), N_("Th"), N_("Fr"), N_("Sa"), N_("Su") };
    return tr(names[i % 7]);
}

static int days_in(int y, int m)
{
    static const int md[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return md[m - 1] + (m == 2 && ((y % 4 == 0 && y % 100) || y % 400 == 0));
}

/* the weekday of the 1st, 0 = Monday */
static int first_weekday(int y, int m)
{
    int yy = y, mm = m;
    if (mm < 3) { mm += 12; yy--; }
    int h = (1 + 13 * (mm + 1) / 5 + yy + yy / 4 - yy / 100 + yy / 400) % 7;       /* 0 = Saturday */
    return (h + 5) % 7;
}

enum { H_PREV = 1, H_NEXT, H_TODAY, H_OPEN, H_NET, H_MUTE, H_VOL, H_KBD, H_SETTINGS };

static rect_t cal_cell(rect_t p, int idx)
{
    int cw = (p.w - 32) / 7, ch = 38;
    return R(p.x + 16 + (idx % 7) * cw, p.y + 164 + (idx / 7) * ch, cw, ch);
}

static void draw_calendar(surface_t *s, rect_t p)
{
    struct datetime dt;
    rtc_now(&dt);
    char b[64];
    snprintf(b, sizeof(b), "%02d:%02d", dt.hour, dt.minute);
    gfx_text(s, font_light, p.x + 20, p.y + 14, b, theme.text);
    format_date(&dt, b, sizeof(b));
    gfx_text(s, font_ui_md, p.x + 22, p.y + 66, b, theme.text_dim);
    gfx_fill(s, p.x + 16, p.y + 94, p.w - 32, 1, ALPHA(0xFFFFFF, 20));

    int y = dt.year, m = dt.month + cal_off;
    while (m > 12) { m -= 12; y++; }
    while (m < 1) { m += 12; y--; }
    rect_t prev = R(p.x + 12, p.y + 102, 36, 32), next = R(p.x + p.w - 48, p.y + 102, 36, 32);
    for (int i = 0; i < 2; i++) {
        rect_t r = i ? next : prev;
        if (hot == (i ? H_NEXT : H_PREV)) gfx_round_rect(s, r.x, r.y, r.w, r.h, 8, ALPHA(0xFFFFFF, 22));
        gfx_text_center(s, font_ui_bold, r, i ? "›" : "‹", theme.text);
    }
    snprintf(b, sizeof(b), "%s %d", month_name(m), y);
    gfx_text_center(s, font_ui_bold, R(p.x + 52, p.y + 102, p.w - 104, 32), b, theme.text);
    int cw = (p.w - 32) / 7;
    for (int i = 0; i < 7; i++)
        gfx_text_center(s, font_ui, R(p.x + 16 + i * cw, p.y + 138, cw, 22), weekday_short(i), i >= 5 ? theme.accent2 : theme.text_faint);
    int first = first_weekday(y, m), days = days_in(y, m);
    for (int d = 1; d <= days; d++) {
        int idx = first + d - 1;
        rect_t c = cal_cell(p, idx);
        rect_t r = R(c.x + 2, c.y + 2, c.w - 4, c.h - 4);
        bool today = cal_off == 0 && d == dt.day;
        if (today) gfx_round_rect(s, r.x, r.y, r.w, r.h, r.h / 2, theme.accent);
        snprintf(b, sizeof(b), "%d", d);
        gfx_text_center(s, today ? font_ui_bold : font_ui, r, b, today ? 0xFFFFFFFFu : (idx % 7 >= 5 ? theme.accent2 : theme.text));
    }
    rect_t open = R(p.x + 16, p.y + p.h - 44, p.w - 32, 32);
    gfx_round_rect(s, open.x, open.y, open.w, open.h, 8, hot == H_OPEN ? ALPHA(0xFFFFFF, 28) : ALPHA(0xFFFFFF, 14));
    gfx_text_center(s, font_ui_md, open, tr("Open clock and timers"), theme.text);
}

static bool cal_mouse(rect_t p, int x, int y, int pressed)
{
    int old = hot;
    hot = -1;
    if (rect_has(R(p.x + 12, p.y + 102, 36, 32), x, y)) hot = H_PREV;
    else if (rect_has(R(p.x + p.w - 48, p.y + 102, 36, 32), x, y)) hot = H_NEXT;
    else if (rect_has(R(p.x + 16, p.y + p.h - 44, p.w - 32, 32), x, y)) hot = H_OPEN;
    if (old != hot) dirty_panel();
    if (pressed & BTN_LEFT) {
        if (hot == H_PREV) { cal_off--; dirty_panel(); }
        else if (hot == H_NEXT) { cal_off++; dirty_panel(); }
        else if (hot == H_OPEN) { tray_panel_close(); app_launch("clock"); }
    }
    return true;
}

/* ------------------------------------------------------------------------
 * quick settings
 * ---------------------------------------------------------------------- */

static void net_summary(char *title, size_t tn, char *sub, size_t sn, int *state)
{
    *state = 0;
    title[0] = sub[0] = 0;
    struct net_info best;
    bool have = false;
    for (int i = 0; i < net_iface_count(); i++) {
        struct net_info ni;
        if (!net_iface_get(i, &ni)) continue;
        int v = !ni.link ? 1 : !ni.ip ? 2 : 3;
        if (!have || v > *state) { best = ni; *state = v; have = true; }
    }
    if (!have) {
        strlcpy(title, tr("No network adapter"), tn);
        strlcpy(sub, tr("No driver found a network card"), sn);
        return;
    }
    strlcpy(title, best.driver, tn);
    if (*state == 1) strlcpy(sub, tr("Cable unplugged"), sn);
    else if (*state == 2) strlcpy(sub, tr("Waiting for an address"), sn);
    else {
        char ip[20];
        ip_to_str(best.ip, ip);
        snprintf(sub, sn, "%s  ·  %s", tr("Connected"), ip);
    }
}

static rect_t vol_track(rect_t p) { return R(p.x + 64, p.y + 172, p.w - 64 - 84, 8); }

static void draw_quick(surface_t *s, rect_t p)
{
    gfx_text(s, font_bold_lg, p.x + 20, p.y + 16, tr("Quick settings"), theme.text);

    char title[64], sub[64];
    int st;
    net_summary(title, sizeof(title), sub, sizeof(sub), &st);
    rect_t net = R(p.x + 16, p.y + 64, p.w - 32, 64);
    gfx_round_rect(s, net.x, net.y, net.w, net.h, 12, hot == H_NET ? ALPHA(0xFFFFFF, 26) : ALPHA(0xFFFFFF, 14));
    icon_draw(s, ICON_ETHERNET, net.x + 14, net.y + 14, 36);
    color_t dot = st == 3 ? theme.success : st == 2 ? theme.warning : theme.danger;
    gfx_circle(s, (float)net.x + 46, (float)net.y + 46, 6.0f, HEX(0x1B1F33));
    gfx_circle(s, (float)net.x + 46, (float)net.y + 46, 4.5f, dot);
    gfx_text_ellipsis(s, font_ui_bold, net.x + 62, net.y + 12, net.w - 76, title, theme.text);
    gfx_text_ellipsis(s, font_ui, net.x + 62, net.y + 36, net.w - 76, sub, theme.text_dim);

    rect_t sound = R(p.x + 16, p.y + 144, p.w - 32, 64);
    gfx_round_rect(s, sound.x, sound.y, sound.w, sound.h, 12, ALPHA(0xFFFFFF, 14));
    if (!audio_available()) {
        icon_draw(s, ICON_SOUND, sound.x + 14, sound.y + 14, 36);
        gfx_text(s, font_ui_bold, sound.x + 62, sound.y + 12, tr("Sound"), theme.text);
        gfx_text(s, font_ui, sound.x + 62, sound.y + 36, tr("No sound card found"), theme.text_dim);
    } else {
        rect_t mute = R(p.x + 28, p.y + 156, 36, 36);
        if (hot == H_MUTE) gfx_round_rect(s, mute.x, mute.y, mute.w, mute.h, 10, ALPHA(0xFFFFFF, 26));
        icon_draw(s, ICON_SOUND, mute.x + 4, mute.y + 4, 28);
        if (audio_muted()) gfx_line_w(s, (float)mute.x + 6, (float)mute.y + 30, (float)mute.x + 30, (float)mute.y + 6, 2.4f, theme.danger);
        rect_t t = vol_track(p);
        t.y = sound.y + 28;
        gfx_round_rect(s, t.x, t.y, t.w, t.h, 4, ALPHA(0xFFFFFF, 30));
        int v = audio_muted() ? 0 : audio_volume();
        gfx_round_rect(s, t.x, t.y, MAX(8, t.w * v / 100), t.h, 4, theme.accent);
        gfx_circle(s, (float)(t.x + t.w * v / 100), (float)(t.y + 4), 9.0f, 0xFFFFFFFFu);
        char b[16];
        if (audio_muted()) strlcpy(b, tr("Muted"), sizeof(b)); else snprintf(b, sizeof(b), "%d%%", v);
        gfx_text_right(s, font_ui_md, sound.x + sound.w - 14, sound.y + 22, b, theme.text);
    }

    rect_t kbd = R(p.x + 16, p.y + 220, p.w - 32, 44);
    gfx_round_rect(s, kbd.x, kbd.y, kbd.w, kbd.h, 12, hot == H_KBD ? ALPHA(0xFFFFFF, 26) : ALPHA(0xFFFFFF, 14));
    gfx_text(s, font_ui, kbd.x + 16, kbd.y + 6, tr("Keyboard layout"), theme.text_faint);
    gfx_text_ellipsis(s, font_ui_md, kbd.x + 16, kbd.y + 23, kbd.w - 100, keymap_long(), theme.text);
    gfx_text_right(s, font_ui_md, kbd.x + kbd.w - 16, kbd.y + 14, keymap_short(), theme.accent2);

    rect_t st_btn = R(p.x + 16, p.y + p.h - 52, p.w - 32, 36);
    gfx_round_rect(s, st_btn.x, st_btn.y, st_btn.w, st_btn.h, 10, hot == H_SETTINGS ? theme.accent2 : theme.accent);
    gfx_text_center(s, font_ui_md, st_btn, tr("All settings"), 0xFFFFFFFFu);
}

static void set_volume_from(rect_t p, int x)
{
    rect_t t = vol_track(p);
    int v = CLAMP((x - t.x) * 100 / MAX(1, t.w), 0, 100);
    if (audio_muted()) audio_set_muted(false);
    audio_set_volume(v);
    dirty_panel();
}

static bool quick_mouse(rect_t p, int x, int y, int buttons, int pressed, int released)
{
    if (released & BTN_LEFT) dragging_volume = false;
    if (dragging_volume && (buttons & BTN_LEFT)) { set_volume_from(p, x); return true; }
    int old = hot;
    hot = -1;
    if (rect_has(R(p.x + 16, p.y + 64, p.w - 32, 64), x, y)) hot = H_NET;
    else if (audio_available() && rect_has(R(p.x + 28, p.y + 156, 36, 36), x, y)) hot = H_MUTE;
    else if (audio_available() && rect_has(R(p.x + 64, p.y + 144, p.w - 64 - 16, 64), x, y)) hot = H_VOL;
    else if (rect_has(R(p.x + 16, p.y + 220, p.w - 32, 44), x, y)) hot = H_KBD;
    else if (rect_has(R(p.x + 16, p.y + p.h - 52, p.w - 32, 36), x, y)) hot = H_SETTINGS;
    if (old != hot) dirty_panel();
    if (pressed & BTN_LEFT) {
        switch (hot) {
        case H_NET: tray_panel_close(); app_launch("netinfo"); break;
        case H_MUTE: audio_set_muted(!audio_muted()); dirty_panel(); break;
        case H_VOL: dragging_volume = true; set_volume_from(p, x); break;
        case H_KBD:
            keymap_next();
            conf_set(&sysconf, "keyboard", keymap_current());
            sys_save_conf();
            dirty_panel();
            wm_dirty(R(wm_screen_w() - 300, wm_screen_h() - TB_H, 300, TB_H));
            break;
        case H_SETTINGS: tray_panel_close(); app_launch("settings"); break;
        default: break;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------
 * the overlay interface
 * ---------------------------------------------------------------------- */

void tray_panel_draw(surface_t *s, rect_t clip)
{
    if (!tp_kind) return;
    rect_t p = panel_rect();
    if (!rect_overlaps(R(p.x - 24, p.y - 20, p.w + 48, p.h + 56), clip)) return;
    gfx_shadow(s, p.x, p.y + 6, p.w, p.h, 18, 22, 130);
    gfx_round_rect(s, p.x, p.y, p.w, p.h, 16, ALPHA(0x181C30, 246));
    gfx_round_outline(s, p.x, p.y, p.w, p.h, 16, ALPHA(0xFFFFFF, 24));
    surface_t sub = *s;
    sub.clip = rect_intersect(clip, p);
    if (tp_kind == TP_CAL) draw_calendar(&sub, p);
    else draw_quick(&sub, p);
}

/* returns true when the event was used */
bool tray_panel_mouse(int x, int y, int buttons, int pressed, int released, int wheel)
{
    if (!tp_kind) return false;
    rect_t p = panel_rect();
    if (rect_has(p, x, y) || dragging_volume) {
        if (tp_kind == TP_CAL) {
            if (wheel && rect_has(p, x, y)) { cal_off += wheel > 0 ? -1 : 1; dirty_panel(); return true; }
            return cal_mouse(p, x, y, pressed);
        }
        if (wheel && rect_has(p, x, y) && audio_available()) {
            audio_set_volume(audio_volume() + wheel * 5);
            dirty_panel();
            return true;
        }
        return quick_mouse(p, x, y, buttons, pressed, released);
    }
    if (hot >= 0) { hot = -1; dirty_panel(); }
    if (pressed) {
        bool on_anchor = rect_has(tp_anchor, x, y);
        tray_panel_close();
        return on_anchor;                                   /* the click that closes it must not open it again */
    }
    return false;
}

bool tray_panel_key(int key, bool pressed)
{
    if (!tp_kind) return false;
    if (!pressed) return true;
    if (key == KEY_ESC) { tray_panel_close(); return true; }
    if (tp_kind == TP_CAL) {
        if (key == KEY_LEFT || key == KEY_PAGEUP) { cal_off--; dirty_panel(); }
        else if (key == KEY_RIGHT || key == KEY_PAGEDOWN) { cal_off++; dirty_panel(); }
        else if (key == KEY_HOME) { cal_off = 0; dirty_panel(); }
    } else if (key == KEY_LEFT || key == KEY_RIGHT || key == KEY_UP || key == KEY_DOWN) {
        if (audio_available()) {
            audio_set_volume(audio_volume() + ((key == KEY_RIGHT || key == KEY_UP) ? 5 : -5));
            dirty_panel();
        }
    }
    return true;
}
