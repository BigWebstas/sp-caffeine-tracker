// Caffeine: quick-log drinks from the watch. The phone side (src/pkjs) fetches the drink list from
// Home Assistant and publishes each log to MQTT; the Caffeine Tracker MQTT plugin writes it to the log.
#include <pebble.h>

#define MAX_DRINKS 16
#define PERSIST_COUNT 1
#define PERSIST_DRINKS 2
#define PERSIST_THEME 3

enum { MSG_LIST_BEGIN = 1, MSG_DRINK = 2, MSG_SUMMARY = 3, MSG_LOG = 4, MSG_RESULT = 5, MSG_REFRESH = 6, MSG_THEME = 7 };

// Theme: follow the watch's dark mode setting, or force light / dark from the phone settings page
enum { THEME_AUTO = 0, THEME_LIGHT = 1, THEME_DARK = 2 };
static int s_theme_mode = THEME_AUTO;
static void theme_apply(void);

typedef struct {
  char id[24];
  char name[24];
  uint16_t mg;
} Drink;

static Drink s_drinks[MAX_DRINKS];
static int s_count;
static int s_level = -1, s_today_mg, s_today_count;
static char s_flash[40];
static char s_summary[40];
static AppTimer *s_flash_timer;

static int s_when_drink;

static const struct { const char *label; int ago; } WHEN[] = {
    {"Just now", 0}, {"15 min ago", 15}, {"30 min ago", 30}, {"1 hour ago", 60}, {"2 hours ago", 120}, {"3 hours ago", 180}};
#define WHEN_COUNT ((int)(sizeof(WHEN) / sizeof(WHEN[0])))

static bool s_flash_ok = true;
static void flash_show(const char *msg, bool ok);
static void view_redraw_all(void);
#define flash(msg) flash_show((msg), true)

#ifdef PBL_PLATFORM_EMERY
static void send_simple(int type) {
  DictionaryIterator *it;
  if (app_message_outbox_begin(&it) != APP_MSG_OK) return;
  dict_write_int32(it, MESSAGE_KEY_MSG_TYPE, type);
  app_message_outbox_send();
}
#endif

static void log_drink(int index, int ago) {
  DictionaryIterator *it;
  if (index < 0 || index >= s_count) return;
  if (app_message_outbox_begin(&it) != APP_MSG_OK) {
    flash("Busy, try again");
    return;
  }
  dict_write_int32(it, MESSAGE_KEY_MSG_TYPE, MSG_LOG);
  dict_write_cstring(it, MESSAGE_KEY_DRINK_ID, s_drinks[index].id);
  dict_write_int32(it, MESSAGE_KEY_AGO_MIN, ago);
  app_message_outbox_send();
  char buf[40];
  snprintf(buf, sizeof(buf), "Sending %s...", s_drinks[index].name);
  flash(buf);
}

static void save_drinks(void) {
  persist_write_int(PERSIST_COUNT, s_count);
  persist_write_data(PERSIST_DRINKS, s_drinks, sizeof(Drink) * s_count);
}

static void load_drinks(void) {
  s_count = persist_exists(PERSIST_COUNT) ? persist_read_int(PERSIST_COUNT) : 0;
  if (s_count > MAX_DRINKS || s_count < 0) s_count = 0;
  if (s_count) persist_read_data(PERSIST_DRINKS, s_drinks, sizeof(Drink) * s_count);
}

static void update_summary(void) {
  if (s_level < 0) {
    snprintf(s_summary, sizeof(s_summary), "Select to refresh");
  } else {
    snprintf(s_summary, sizeof(s_summary), "%d mg now, %d today", s_level, s_today_mg);
  }
}

static void inbox_received(DictionaryIterator *it, void *ctx) {
  Tuple *type = dict_find(it, MESSAGE_KEY_MSG_TYPE);
  if (!type) return;
  switch (type->value->int32) {
    case MSG_LIST_BEGIN: {
      Tuple *total = dict_find(it, MESSAGE_KEY_DRINK_TOTAL);
      s_count = total ? (int)total->value->int32 : 0;
      if (s_count > MAX_DRINKS) s_count = MAX_DRINKS;
      if (s_count < 0) s_count = 0;
      memset(s_drinks, 0, sizeof(s_drinks));
      break;
    }
    case MSG_DRINK: {
      Tuple *idx = dict_find(it, MESSAGE_KEY_DRINK_INDEX);
      Tuple *id = dict_find(it, MESSAGE_KEY_DRINK_ID);
      Tuple *name = dict_find(it, MESSAGE_KEY_DRINK_NAME);
      Tuple *mg = dict_find(it, MESSAGE_KEY_DRINK_MG);
      if (!idx || !id || !name || idx->value->int32 < 0 || idx->value->int32 >= MAX_DRINKS) break;
      Drink *d = &s_drinks[idx->value->int32];
      snprintf(d->id, sizeof(d->id), "%s", id->value->cstring);
      snprintf(d->name, sizeof(d->name), "%s", name->value->cstring);
      d->mg = mg ? (uint16_t)mg->value->int32 : 0;
      if (idx->value->int32 + 1 > s_count) s_count = idx->value->int32 + 1;
      if (idx->value->int32 + 1 == s_count) save_drinks();
      break;
    }
    case MSG_SUMMARY: {
      Tuple *l = dict_find(it, MESSAGE_KEY_LEVEL_MG);
      Tuple *m = dict_find(it, MESSAGE_KEY_TODAY_MG);
      Tuple *c = dict_find(it, MESSAGE_KEY_TODAY_COUNT);
      s_level = l ? (int)l->value->int32 : -1;
      s_today_mg = m ? (int)m->value->int32 : 0;
      s_today_count = c ? (int)c->value->int32 : 0;
      update_summary();
      break;
    }
    case MSG_THEME: {
      Tuple *t = dict_find(it, MESSAGE_KEY_THEME);
      int mode = t ? (int)t->value->int32 : THEME_AUTO;
      if (mode < THEME_AUTO || mode > THEME_DARK) mode = THEME_AUTO;
      if (mode != s_theme_mode) {
        s_theme_mode = mode;
        persist_write_int(PERSIST_THEME, mode);
        theme_apply();
      }
      break;
    }
    case MSG_RESULT: {
      Tuple *code = dict_find(it, MESSAGE_KEY_STATUS_CODE);
      Tuple *msg = dict_find(it, MESSAGE_KEY_STATUS_MSG);
      bool ok = code && code->value->int32 == 0;
      if (ok) vibes_short_pulse();
      else vibes_double_pulse();
      flash_show(msg ? msg->value->cstring : "Done", ok);
      break;
    }
  }
  view_redraw_all();
}

static void outbox_failed(DictionaryIterator *it, AppMessageResult reason, void *ctx) {
  flash_show("Phone not reachable", false);
}


static void sweep_row(int row);
// ---------------------------------------------------------------------------------------------
// UI: one custom-drawn list view, used for the drinks and for the "when" picker. Styled like the
// system menus (light or dark, following the watch), with animated scrolling, a sweep-fill when a
// drink is logged, a toast that slides up, and touch (tap, drag, hold) on Pebble Time 2.
// ---------------------------------------------------------------------------------------------
#define GAP 0
#define ROW_H PBL_IF_ROUND_ELSE(44, (PBL_DISPLAY_HEIGHT > 200 ? 52 : 44))
#define HEADER_H PBL_IF_ROUND_ELSE(50, (PBL_DISPLAY_HEIGHT > 200 ? 46 : 38))
#define MARGIN PBL_IF_ROUND_ELSE(16, 0)
#define ALIGN PBL_IF_ROUND_ELSE(GTextAlignmentCenter, GTextAlignmentLeft)

// Colours follow the system UI: white or black background with the opposite text, and the selected row
// filled with the system highlight colour (Vivid Cerulean, PebbleOS's default) with legible text over it.
typedef struct {
  GColor bg, fg, muted, line, hl, hl_fg;
} Theme;
static Theme s_th;
static bool s_dark;

static void theme_colors(bool dark) {
  s_dark = dark;
  s_th.bg = dark ? GColorBlack : GColorWhite;
  s_th.fg = dark ? GColorWhite : GColorBlack;
#ifdef PBL_COLOR
  s_th.muted = dark ? GColorLightGray : GColorDarkGray;
  s_th.line = dark ? GColorDarkGray : GColorLightGray;
  s_th.hl = GColorVividCerulean;
  s_th.hl_fg = gcolor_legible_over(s_th.hl);
#else
  s_th.muted = s_th.fg;
  s_th.line = s_th.fg;
  s_th.hl = s_th.fg;
  s_th.hl_fg = s_th.bg;
#endif
}

typedef struct Tween {
  int *value;
  int from, to;
  Animation *anim;
  Layer *layer;
} Tween;

static void tween_update(Animation *a, const AnimationProgress p) {
  Tween *t = animation_get_context(a);
  *t->value = t->from + (int)(((int64_t)(t->to - t->from) * p) / ANIMATION_NORMALIZED_MAX);
  layer_mark_dirty(t->layer);
}

static void tween_stopped(Animation *a, bool finished, void *ctx) {
  Tween *t = ctx;
  if (t->anim == a) t->anim = NULL;
}

static const AnimationImplementation TWEEN_IMPL = {.update = tween_update};

static void tween_to(Tween *t, int to, int ms, AnimationCurve curve) {
  if (t->anim) {
    animation_unschedule(t->anim);
    t->anim = NULL;
  }
  t->from = *t->value;
  t->to = to;
  if (t->from == t->to) return;
  Animation *a = animation_create();
  animation_set_implementation(a, &TWEEN_IMPL);
  animation_set_duration(a, ms);
  animation_set_curve(a, curve);
  animation_set_handlers(a, (AnimationHandlers){.stopped = tween_stopped}, t);
  t->anim = a;
  animation_schedule(a);
}

static void tween_cancel(Tween *t) {
  if (t->anim) {
    animation_unschedule(t->anim);
    t->anim = NULL;
  }
}

typedef enum { VIEW_DRINKS, VIEW_WHEN } ViewKind;

typedef struct View {
  ViewKind kind;
  Window *win;
  Layer *layer;
  int sel;
  int scroll, scroll_to;
  Tween scroll_tw;
  int sweep, sweep_row;
  Tween sweep_tw;
  // touch
  int touch_x0, touch_y0, touch_scroll0;
  bool touching, moved, swiping, long_fired;
  AppTimer *long_timer;
} View;

static View s_drinks_view = {.kind = VIEW_DRINKS};
static View s_when_view = {.kind = VIEW_WHEN};
static View *s_active;

static int s_toast = 0; // 0..1000, how far the toast has slid up
static Tween s_toast_tw;

static int item_count(View *v) { return v->kind == VIEW_DRINKS ? s_count : WHEN_COUNT; }

static void item_text(View *v, int i, char *title, size_t tn, char *right, size_t rn) {
  if (v->kind == VIEW_DRINKS) {
    snprintf(title, tn, "%s", s_drinks[i].name);
    snprintf(right, rn, "%d mg", s_drinks[i].mg);
  } else {
    snprintf(title, tn, "%s", WHEN[i].label);
    right[0] = 0;
  }
}

static int viewport_h(Layer *l) { return layer_get_bounds(l).size.h - HEADER_H; }
static int content_h(View *v) { return item_count(v) * (ROW_H + GAP) + GAP; }
static int clamp_scroll(View *v, int s) {
  int max = content_h(v) - viewport_h(v->layer);
  if (max < 0) max = 0;
  return s < 0 ? 0 : (s > max ? max : s);
}

static void scroll_to_sel(View *v, bool animate) {
  int want = v->sel * (ROW_H + GAP) + GAP + ROW_H / 2 - viewport_h(v->layer) / 2;
  v->scroll_to = clamp_scroll(v, want);
  layer_mark_dirty(v->layer); // the highlight moved even when the scroll position doesn't (first/last row)
  if (animate) {
    tween_to(&v->scroll_tw, v->scroll_to, 220, AnimationCurveEaseOut);
  } else {
    tween_cancel(&v->scroll_tw);
    v->scroll = v->scroll_to;
    layer_mark_dirty(v->layer);
  }
}

static GColor level_color(void) {
#ifdef PBL_COLOR
  if (s_level < 0) return s_th.line;
  if (s_level < 50) return s_dark ? GColorGreen : GColorIslamicGreen;
  if (s_level < 150) return s_dark ? GColorChromeYellow : GColorOrange;
  return s_dark ? GColorRed : GColorDarkCandyAppleRed;
#else
  return s_th.fg;
#endif
}

static void draw_header(GContext *g, GRect b, View *v) {
  graphics_context_set_fill_color(g, s_th.bg);
  graphics_fill_rect(g, GRect(0, 0, b.size.w, HEADER_H), 0, GCornerNone);
  GRect r = GRect(MARGIN + 6, PBL_IF_ROUND_ELSE(6, 1), b.size.w - 2 * MARGIN - 12, 22);
  GRect r2 = GRect(r.origin.x, r.origin.y + 24, r.size.w, 16);
  char buf[40], sub[40];
  if (v->kind == VIEW_DRINKS) {
    if (s_level < 0) snprintf(buf, sizeof(buf), "Caffeine");
    else snprintf(buf, sizeof(buf), "%d mg now", s_level);
    if (s_level < 0) snprintf(sub, sizeof(sub), "Waiting for data");
    else snprintf(sub, sizeof(sub), "%d today, %d mg", s_today_count, s_today_mg);
  } else {
    snprintf(buf, sizeof(buf), "%s", s_drinks[s_when_drink].name);
    snprintf(sub, sizeof(sub), "When?");
  }
  graphics_context_set_text_color(g, s_th.fg);
  graphics_draw_text(g, buf, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD), r, GTextOverflowModeTrailingEllipsis, ALIGN, NULL);
  if (HEADER_H > 40) {
    graphics_context_set_text_color(g, s_th.muted);
    graphics_draw_text(g, sub, fonts_get_system_font(FONT_KEY_GOTHIC_14), r2, GTextOverflowModeTrailingEllipsis, ALIGN, NULL);
  }
  // hairline under the header, with the caffeine level drawn over it as a bar on the drinks list
  graphics_context_set_fill_color(g, s_th.line);
  graphics_fill_rect(g, GRect(0, HEADER_H - 1, b.size.w, 1), 0, GCornerNone);
  if (v->kind == VIEW_DRINKS && s_level >= 0) {
    int w = (b.size.w * (s_level > 300 ? 300 : s_level)) / 300;
    graphics_context_set_fill_color(g, level_color());
    graphics_fill_rect(g, GRect(0, HEADER_H - 3, w, 3), 0, GCornerNone);
  }
}

static void draw_row(GContext *g, GRect r, View *v, int i, bool selected) {
  char title[28], right[12];
  item_text(v, i, title, sizeof(title), right, sizeof(right));
  GColor text = selected ? s_th.hl_fg : s_th.fg;
  GColor sub = selected ? s_th.hl_fg : s_th.muted;
  if (selected) {
    graphics_context_set_fill_color(g, s_th.hl);
    graphics_fill_rect(g, r, 0, GCornerNone);
  }
  if (v->sweep_row == i && v->sweep > 0) {
    // a logged drink fills its row left to right
    GColor fill = PBL_IF_COLOR_ELSE(s_dark ? GColorIslamicGreen : GColorMalachite, s_th.fg);
    graphics_context_set_fill_color(g, fill);
    graphics_fill_rect(g, GRect(r.origin.x, r.origin.y, r.size.w * v->sweep / 1000, r.size.h), 0, GCornerNone);
    text = sub = PBL_IF_COLOR_ELSE(gcolor_legible_over(fill), s_th.bg);
  }
  GRect tr = GRect(r.origin.x + PBL_IF_ROUND_ELSE(8, 6), 0, r.size.w - PBL_IF_ROUND_ELSE(16, 12), 28);
  if (right[0]) {
    // title over a subtitle, like a system menu cell
    tr.origin.y = r.origin.y + (r.size.h - 44) / 2 - 3;
    graphics_context_set_text_color(g, text);
    graphics_draw_text(g, title, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD), tr, GTextOverflowModeTrailingEllipsis, ALIGN, NULL);
    graphics_context_set_text_color(g, sub);
    graphics_draw_text(g, right, fonts_get_system_font(FONT_KEY_GOTHIC_18), GRect(tr.origin.x, tr.origin.y + 24, tr.size.w, 22),
                       GTextOverflowModeTrailingEllipsis, ALIGN, NULL);
  } else {
    tr.origin.y = r.origin.y + (r.size.h - 28) / 2 - 2;
    graphics_context_set_text_color(g, text);
    graphics_draw_text(g, title, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD), tr, GTextOverflowModeTrailingEllipsis, ALIGN, NULL);
  }
}

static void draw_toast(GContext *g, GRect b) {
  if (s_toast <= 0 || !s_flash[0]) return;
  int h = 40;
  int y = b.size.h - (h + 6) * s_toast / 1000;
  GRect r = GRect(MARGIN + PBL_IF_ROUND_ELSE(14, 0), y, b.size.w - 2 * MARGIN - PBL_IF_ROUND_ELSE(28, 0), h);
  graphics_context_set_fill_color(g, PBL_IF_COLOR_ELSE(s_flash_ok ? GColorDarkGreen : GColorDarkCandyAppleRed, s_th.fg));
  graphics_fill_rect(g, r, 8, GCornersAll);
  graphics_context_set_text_color(g, PBL_IF_COLOR_ELSE(GColorWhite, s_th.bg));
  graphics_draw_text(g, s_flash, fonts_get_system_font(FONT_KEY_GOTHIC_14_BOLD), GRect(r.origin.x + 6, r.origin.y + 2, r.size.w - 12, 36),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
}

static void view_update(Layer *l, GContext *g) {
  View *v = *(View **)layer_get_data(l);
  GRect b = layer_get_bounds(l);
  graphics_context_set_fill_color(g, s_th.bg);
  graphics_fill_rect(g, b, 0, GCornerNone);
  int n = item_count(v);
  if (n == 0) {
    graphics_context_set_text_color(g, s_th.muted);
    graphics_draw_text(g, "Waiting for the drink list from the MQTT plugin...", fonts_get_system_font(FONT_KEY_GOTHIC_18),
                       GRect(MARGIN + 6, HEADER_H + 14, b.size.w - 2 * MARGIN - 12, 90), GTextOverflowModeWordWrap, GTextAlignmentCenter, NULL);
  }
  for (int i = 0; i < n; i++) {
    int y = HEADER_H + GAP + i * (ROW_H + GAP) - v->scroll;
    if (y + ROW_H < HEADER_H || y > b.size.h) continue;
    draw_row(g, GRect(MARGIN, y, b.size.w - 2 * MARGIN, ROW_H), v, i, i == v->sel);
  }
  draw_header(g, b, v);
  draw_toast(g, b);
}

static void view_redraw_all(void) {
  if (s_drinks_view.layer) {
    if (s_drinks_view.sel >= s_count) s_drinks_view.sel = s_count > 0 ? s_count - 1 : 0;
    layer_mark_dirty(s_drinks_view.layer);
  }
  if (s_when_view.layer) layer_mark_dirty(s_when_view.layer);
}

static void theme_apply(void) {
  bool dark = s_theme_mode == THEME_DARK;
#if PBL_API_EXISTS(dark_mode_service_peek)
  if (s_theme_mode == THEME_AUTO) dark = dark_mode_service_peek();
#endif
  theme_colors(dark);
  if (s_drinks_view.win) window_set_background_color(s_drinks_view.win, s_th.bg);
  if (s_when_view.win) window_set_background_color(s_when_view.win, s_th.bg);
  view_redraw_all();
}

#if PBL_API_EXISTS(dark_mode_service_subscribe)
static void dark_mode_changed(bool is_dark) { theme_apply(); }
#endif

// ---- toast ----
static void toast_hide(void *data) {
  s_flash_timer = NULL;
  tween_to(&s_toast_tw, 0, 250, AnimationCurveEaseIn);
}

static void flash_show(const char *msg, bool ok) {
  snprintf(s_flash, sizeof(s_flash), "%s", msg);
  s_flash_ok = ok;
  if (s_flash_timer) app_timer_cancel(s_flash_timer);
  s_flash_timer = app_timer_register(3500, toast_hide, NULL);
  if (s_active) {
    s_toast_tw.layer = s_active->layer;
    tween_to(&s_toast_tw, 1000, 260, AnimationCurveEaseOut);
  }
}

static void sweep_row(int row) {
  View *v = &s_drinks_view;
  v->sweep_row = row;
  tween_cancel(&v->sweep_tw);
  v->sweep = 0;
  tween_to(&v->sweep_tw, 1000, 450, AnimationCurveEaseInOut);
}

static void sweep_clear(void *data) {
  s_drinks_view.sweep = 0;
  s_drinks_view.sweep_row = -1;
  if (s_drinks_view.layer) layer_mark_dirty(s_drinks_view.layer);
}

// ---- actions ----
static void when_push(int drink);

static void view_select(View *v, int i) {
  if (i < 0 || i >= item_count(v)) return;
  if (v->kind == VIEW_DRINKS) {
    log_drink(i, 0);
    sweep_row(i);
    app_timer_register(1400, sweep_clear, NULL);
  } else {
    log_drink(s_when_drink, WHEN[i].ago);
    window_stack_pop(true);
  }
}

static void view_long(View *v, int i) {
  if (v->kind == VIEW_DRINKS && i >= 0 && i < s_count) {
    vibes_short_pulse();
    when_push(i);
  }
}

#ifdef PBL_PLATFORM_EMERY
static void view_refresh(void) {
  send_simple(MSG_REFRESH);
  flash("Refreshing...");
}
#endif

static void move_sel(View *v, int d) {
  int n = item_count(v);
  if (n == 0) return;
  int next = v->sel + d;
  if (next < 0) next = 0;
  if (next >= n) next = n - 1;
  if (next == v->sel) return;
  v->sel = next;
  scroll_to_sel(v, true);
}

// ---- buttons ----
static void up_click(ClickRecognizerRef r, void *ctx) { move_sel(ctx, -1); }
static void down_click(ClickRecognizerRef r, void *ctx) { move_sel(ctx, 1); }
static void select_click(ClickRecognizerRef r, void *ctx) { view_select(ctx, ((View *)ctx)->sel); }
static void select_long(ClickRecognizerRef r, void *ctx) { view_long(ctx, ((View *)ctx)->sel); }

static void click_config(void *ctx) {
  window_single_repeating_click_subscribe(BUTTON_ID_UP, 120, up_click);
  window_single_repeating_click_subscribe(BUTTON_ID_DOWN, 120, down_click);
  window_single_click_subscribe(BUTTON_ID_SELECT, select_click);
  window_long_click_subscribe(BUTTON_ID_SELECT, 500, select_long, NULL);
}

// ---- touch (Pebble Time 2): tap a row, drag to scroll, hold a row for the time picker, swipe right to go back ----
#ifdef PBL_PLATFORM_EMERY
static int row_at(View *v, int y) {
  int rel = y - HEADER_H - GAP + v->scroll;
  if (rel < 0) return -1;
  int i = rel / (ROW_H + GAP);
  if (rel % (ROW_H + GAP) >= ROW_H || i >= item_count(v)) return -1;
  return i;
}

static void touch_long(void *data) {
  View *v = data;
  v->long_timer = NULL;
  if (!v->touching || v->moved) return;
  int i = row_at(v, v->touch_y0);
  if (i >= 0) {
    v->long_fired = true;
    v->sel = i;
    view_long(v, i);
  }
}

static void touch_handler(const TouchEvent *e, void *ctx) {
  View *v = s_active;
  if (!v || !v->layer) return;
  switch (e->type) {
    case TouchEvent_Touchdown:
      tween_cancel(&v->scroll_tw);
      v->touching = true;
      v->moved = false;
      v->swiping = false;
      v->long_fired = false;
      v->touch_x0 = e->x;
      v->touch_y0 = e->y;
      v->touch_scroll0 = v->scroll;
      if (v->long_timer) app_timer_cancel(v->long_timer);
      v->long_timer = app_timer_register(550, touch_long, v);
      break;
    case TouchEvent_PositionUpdate: {
      if (!v->touching) break;
      int dx = e->x - v->touch_x0;
      int dy = e->y - v->touch_y0;
      int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
      if (!v->moved && !v->swiping && adx > 12 && adx > ady) v->swiping = true; // a sideways swipe goes back
      if (v->swiping) {
        if (v->long_timer) {
          app_timer_cancel(v->long_timer);
          v->long_timer = NULL;
        }
        break;
      }
      if (!v->moved && ady > 8) {
        v->moved = true;
        if (v->long_timer) {
          app_timer_cancel(v->long_timer);
          v->long_timer = NULL;
        }
      }
      if (v->moved) {
        v->scroll = clamp_scroll(v, v->touch_scroll0 - dy);
        layer_mark_dirty(v->layer);
      }
      break;
    }
    case TouchEvent_Liftoff:
      if (v->long_timer) {
        app_timer_cancel(v->long_timer);
        v->long_timer = NULL;
      }
      if (v->touching && v->swiping && e->x - v->touch_x0 > 40) {
        v->touching = false;
        window_stack_pop(true); // swipe right: back, or out of the app from the drinks list
        break;
      }
      if (v->touching && !v->moved && !v->swiping && !v->long_fired) {
        if (e->y < HEADER_H) {
          if (v->kind == VIEW_DRINKS) view_refresh();
          else window_stack_pop(true);
        } else {
          int i = row_at(v, e->y);
          if (i >= 0) {
            v->sel = i;
            layer_mark_dirty(v->layer);
            view_select(v, i);
          }
        }
      }
      v->touching = false;
      break;
  }
}
#endif

// ---- windows ----
static void view_appear(Window *w) {
  View *v = window_get_user_data(w);
  s_active = v;
  s_toast_tw.layer = v->layer;
  s_toast = s_flash_timer ? 1000 : 0; // a toast still showing carries over between windows
#ifdef PBL_PLATFORM_EMERY
  touch_service_subscribe(touch_handler, NULL);
#endif
}

static void view_disappear(Window *w) {
#ifdef PBL_PLATFORM_EMERY
  touch_service_unsubscribe();
#endif
  View *v = window_get_user_data(w);
  if (v->long_timer) {
    app_timer_cancel(v->long_timer);
    v->long_timer = NULL;
  }
  v->touching = false;
}

static void view_load(Window *w) {
  View *v = window_get_user_data(w);
  Layer *root = window_get_root_layer(w);
  v->layer = layer_create_with_data(layer_get_bounds(root), sizeof(View *));
  *(View **)layer_get_data(v->layer) = v;
  layer_set_update_proc(v->layer, view_update);
  layer_add_child(root, v->layer);
  v->scroll_tw = (Tween){.value = &v->scroll, .layer = v->layer};
  v->sweep_tw = (Tween){.value = &v->sweep, .layer = v->layer};
  v->sweep_row = -1;
  if (v->kind == VIEW_WHEN) v->sel = 0;
  scroll_to_sel(v, false);
  s_toast_tw = (Tween){.value = &s_toast, .layer = v->layer};
  window_set_click_config_provider_with_context(w, click_config, v);
}

static void view_unload(Window *w) {
  View *v = window_get_user_data(w);
  tween_cancel(&v->scroll_tw);
  tween_cancel(&v->sweep_tw);
  if (s_toast_tw.layer == v->layer) tween_cancel(&s_toast_tw);
  layer_destroy(v->layer);
  v->layer = NULL;
  if (s_active == v) s_active = NULL;
}

static Window *view_window(View *v) {
  Window *w = window_create();
  window_set_background_color(w, s_th.bg);
  window_set_user_data(w, v);
  window_set_window_handlers(w, (WindowHandlers){.load = view_load, .unload = view_unload, .appear = view_appear, .disappear = view_disappear});
  v->win = w;
  return w;
}

// The picker window is created once and reloaded on every push, so it always opens on "Just now"
static void when_push(int drink) {
  s_when_drink = drink;
  s_when_view.sel = 0;
  s_when_view.scroll = 0;
  window_stack_push(s_when_view.win ? s_when_view.win : view_window(&s_when_view), true);
}

static void init(void) {
  if (persist_exists(PERSIST_THEME)) s_theme_mode = persist_read_int(PERSIST_THEME);
  theme_apply();
#if PBL_API_EXISTS(dark_mode_service_subscribe)
  dark_mode_service_subscribe(dark_mode_changed);
#endif
  load_drinks();
  update_summary();
  app_message_register_inbox_received(inbox_received);
  app_message_register_outbox_failed(outbox_failed);
  app_message_open(256, 128);
#ifdef PBL_PLATFORM_EMERY
  app_touch_navigation_enable(false); // we handle touch ourselves
#endif
  window_stack_push(view_window(&s_drinks_view), true);
}

static void deinit(void) {
#if PBL_API_EXISTS(dark_mode_service_unsubscribe)
  dark_mode_service_unsubscribe();
#endif
  if (s_flash_timer) app_timer_cancel(s_flash_timer);
  window_destroy(s_drinks_view.win);
  if (s_when_view.win) window_destroy(s_when_view.win);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}
