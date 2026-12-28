#include <pebble.h>

// Aplite has 24 KB for code and heap, so keep both buffers small and leave
// room for the action menu and confirmation screen.
#define INBOX_SIZE 128
#define OUTBOX_SIZE 32

#define ERROR_TEXT_SIZE 64
#define JS_READY_TIMEOUT_MS 10000
#define RESPONSE_TIMEOUT_MS 60000
#define LOADING_FRAME_MS 400

#define STATE_OK 0
#define STATE_NOT_CONFIGURED 1
#define STATE_ERROR 2
#define STATE_MASK 0x3
#define FLAG_UNLOCK_ALLOWED (1 << 2)
#define ERROR_KIND_SHIFT 3
#define ERROR_KIND_MASK 0x7
#define FLAG_HAS_LOCATION (1 << 6)

enum ErrorKind {
  ERROR_OTHER = 0,
  ERROR_WRONG_KEY = 1,
  ERROR_UNREACHABLE = 2,
  ERROR_SERVER = 3,
  ERROR_PHONE = 4,
};

typedef enum {
  SCREEN_LOADING,
  SCREEN_NOT_CONFIGURED,
  SCREEN_ERROR,
  SCREEN_READY,
} ScreenState;

// Text and buffers are static because the app stack is small and the drawing
// code is not reentrant.
typedef struct {
  const char *text;
  GFont font;
  GColor color;
  int8_t gap_before;
} DrawLine;

typedef struct {
  int battery;
  int range_km;
  int locked;
  int climate;
  int seat_heat;
  int wheel_heat;
  int battery_heat;
  bool has_location;
  int32_t latitude_e4;
  int32_t longitude_e4;
  int age_seconds;
  time_t received_at;
  bool unlock_allowed;
} CarStatus;

static Window *s_window;
static Layer *s_layer;
static ScreenState s_state;
static int s_page;
static int s_error_kind;
static char s_error_text[ERROR_TEXT_SIZE];
static CarStatus s_status;

static bool s_js_ready;
static bool s_request_sent;
static int s_loading_dots;
static AppTimer *s_loading_timer;
static AppTimer *s_js_timeout_timer;
static AppTimer *s_response_timeout_timer;

static DrawLine s_lines[8];
static uint16_t s_line_heights[8];
static char s_battery_text[16];
static char s_range_text[24];
static char s_status_lock_text[24];
static char s_climate_text[24];
static char s_age_text[24];
static char s_seat_text[24];
static char s_wheel_text[24];
static char s_battery_heat_text[24];
static char s_lat_text[24];
static char s_lon_text[24];

static GColor prv_color_text(void) {
  return COLOR_FALLBACK(GColorWhite, GColorWhite);
}

static GColor prv_color_secondary(void) {
  return COLOR_FALLBACK(GColorLightGray, GColorWhite);
}

static GColor prv_color_accent(void) {
  return COLOR_FALLBACK(GColorPictonBlue, GColorWhite);
}

static void prv_reset_status(void) {
  s_status.battery = -1;
  s_status.range_km = -1;
  s_status.locked = -1;
  s_status.climate = -1;
  s_status.seat_heat = -1;
  s_status.wheel_heat = -1;
  s_status.battery_heat = -1;
  s_status.has_location = false;
  s_status.latitude_e4 = 0;
  s_status.longitude_e4 = 0;
  s_status.age_seconds = -1;
  s_status.received_at = 0;
  s_status.unlock_allowed = false;
}

static void prv_copy_text(char *destination, size_t destination_size, const char *source) {
  size_t i = 0;
  if (source != NULL) {
    while (source[i] != '\0' && i + 1 < destination_size) {
      destination[i] = source[i];
      i++;
    }
  }
  destination[i] = '\0';
}

static void prv_cancel_timer(AppTimer **timer) {
  if (*timer != NULL) {
    app_timer_cancel(*timer);
    *timer = NULL;
  }
}

static void prv_stop_loading_animation(void) {
  prv_cancel_timer(&s_loading_timer);
}

static void prv_mark_dirty(void) {
  if (s_layer != NULL) {
    layer_mark_dirty(s_layer);
  }
}

static void prv_loading_tick(void *context) {
  s_loading_timer = NULL;
  if (s_state != SCREEN_LOADING) {
    return;
  }
  s_loading_dots = (s_loading_dots + 1) % 4;
  prv_mark_dirty();
  s_loading_timer = app_timer_register(LOADING_FRAME_MS, prv_loading_tick, NULL);
}

static void prv_start_loading_animation(void) {
  prv_stop_loading_animation();
  s_loading_dots = 0;
  s_loading_timer = app_timer_register(LOADING_FRAME_MS, prv_loading_tick, NULL);
}

static void prv_set_error(int kind, const char *text) {
  prv_stop_loading_animation();
  prv_cancel_timer(&s_js_timeout_timer);
  prv_cancel_timer(&s_response_timeout_timer);
  s_state = SCREEN_ERROR;
  s_error_kind = kind;
  prv_copy_text(s_error_text, sizeof(s_error_text), text);
  s_page = 0;
  prv_mark_dirty();
}

static void prv_js_timeout(void *context) {
  s_js_timeout_timer = NULL;
  if (s_state == SCREEN_LOADING && !s_request_sent) {
    prv_set_error(ERROR_PHONE, "Open the Pebble app");
  }
}

static void prv_response_timeout(void *context) {
  s_response_timeout_timer = NULL;
  if (s_state == SCREEN_LOADING) {
    prv_set_error(ERROR_PHONE, "No response from phone");
  }
}

static void prv_send_request(void) {
  prv_cancel_timer(&s_js_timeout_timer);
  s_request_sent = true;
  prv_cancel_timer(&s_response_timeout_timer);
  s_response_timeout_timer = app_timer_register(RESPONSE_TIMEOUT_MS, prv_response_timeout, NULL);

  DictionaryIterator *iter;
  AppMessageResult result = app_message_outbox_begin(&iter);
  if (result == APP_MSG_OK) {
    int request = 1;
    dict_write_int(iter, MESSAGE_KEY_Request, &request, sizeof(request), true);
    result = app_message_outbox_send();
  }
  if (result != APP_MSG_OK) {
    prv_set_error(ERROR_PHONE, "Could not send request");
  }
}

static void prv_begin_refresh(void) {
  prv_cancel_timer(&s_js_timeout_timer);
  prv_cancel_timer(&s_response_timeout_timer);
  s_state = SCREEN_LOADING;
  s_request_sent = false;
  s_error_text[0] = '\0';
  prv_start_loading_animation();
  prv_mark_dirty();

  if (s_js_ready) {
    prv_send_request();
  } else {
    s_js_timeout_timer = app_timer_register(JS_READY_TIMEOUT_MS, prv_js_timeout, NULL);
  }
}

static GFont prv_primary_font(GRect bounds) {
  return fonts_get_system_font(bounds.size.w >= 190 ? FONT_KEY_GOTHIC_28_BOLD : FONT_KEY_GOTHIC_24_BOLD);
}

static GFont prv_title_font(GRect bounds) {
  if (bounds.size.w >= 240) {
    return fonts_get_system_font(FONT_KEY_GOTHIC_28_BOLD);
  }
  if (bounds.size.w >= 190) {
    return fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD);
  }
  return fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
}

static GFont prv_row_font(GRect bounds) {
  return fonts_get_system_font(bounds.size.w >= 190 ? FONT_KEY_GOTHIC_18 : FONT_KEY_GOTHIC_14);
}

static GFont prv_small_font(void) {
  return fonts_get_system_font(FONT_KEY_GOTHIC_14);
}

static GFont prv_detail_font(GRect bounds) {
  return fonts_get_system_font(bounds.size.w >= 240 ? FONT_KEY_GOTHIC_18 : FONT_KEY_GOTHIC_14);
}

static int prv_gap_section(GRect bounds) {
  if (bounds.size.w >= 240) {
    return 10;
  }
  if (bounds.size.w >= 190) {
    return 4;
  }
  return 4;
}

static int prv_gap_row(GRect bounds) {
  if (bounds.size.w >= 240) {
    return 4;
  }
  if (bounds.size.w >= 190) {
    return 2;
  }
  return 0;
}

static int prv_dots_y(GRect bounds) {
  return PBL_IF_ROUND_ELSE(bounds.size.h - bounds.size.h / 9, bounds.size.h - 10);
}

static GRect prv_content_rect(GRect bounds) {
  const bool round = PBL_IF_ROUND_ELSE(true, false);
  const int inset_x = round ? bounds.size.w * 15 / 100 : bounds.size.w * 4 / 100;
  const int inset_top = round ? bounds.size.h * 12 / 100 : bounds.size.h * 6 / 100;
  const int bottom = prv_dots_y(bounds) - 8;
  int height = bottom - inset_top;
  if (height < 0) {
    height = 0;
  }
  return GRect(inset_x, inset_top, bounds.size.w - 2 * inset_x, height);
}

static void prv_draw_lines(GContext *ctx, GRect bounds, const DrawLine *lines, int count) {
  const GRect content = prv_content_rect(bounds);
  int total = 0;
  for (int i = 0; i < count; i++) {
    const GRect measure_box = GRect(0, 0, content.size.w, 4096);
    const GSize size = graphics_text_layout_get_content_size(
        lines[i].text, lines[i].font, measure_box, GTextOverflowModeWordWrap, GTextAlignmentCenter);
    s_line_heights[i] = (uint16_t)size.h;
    total += size.h + lines[i].gap_before;
  }

  int y = content.origin.y + (content.size.h - total) / 2;
  if (y < content.origin.y) {
    y = content.origin.y;
  }
  for (int i = 0; i < count; i++) {
    y += lines[i].gap_before;
    graphics_context_set_text_color(ctx, lines[i].color);
    const GRect box = GRect(content.origin.x, y, content.size.w, s_line_heights[i]);
    graphics_draw_text(ctx, lines[i].text, lines[i].font, box, GTextOverflowModeWordWrap,
                       GTextAlignmentCenter, NULL);
    y += s_line_heights[i];
  }
}

static void prv_draw_message(GContext *ctx, GRect bounds, const char *title, const char *detail) {
  int count = 0;
  s_lines[count++] = (DrawLine){
      .text = title,
      .font = prv_title_font(bounds),
      .color = prv_color_text(),
      .gap_before = 0,
  };
  if (detail != NULL && detail[0] != '\0') {
    s_lines[count++] = (DrawLine){
        .text = detail,
        .font = prv_detail_font(bounds),
        .color = prv_color_secondary(),
        .gap_before = (int8_t)prv_gap_section(bounds),
    };
  }
  prv_draw_lines(ctx, bounds, s_lines, count);
}

static const char *prv_locked_text(int value) {
  if (value == 1) {
    return "Locked";
  }
  if (value == 0) {
    return "Unlocked";
  }
  return "Unknown";
}

static const char *prv_on_off_text(int value) {
  if (value == 1) {
    return "On";
  }
  if (value == 0) {
    return "Off";
  }
  return "Unknown";
}

static void prv_format_age(char *buffer, size_t buffer_size) {
  if (s_status.age_seconds < 0) {
    snprintf(buffer, buffer_size, "Updated: unknown");
    return;
  }
  int elapsed = (int)(time(NULL) - s_status.received_at);
  if (elapsed < 0) {
    elapsed = 0;
  }
  const int age = s_status.age_seconds + elapsed;
  if (age < 60) {
    snprintf(buffer, buffer_size, "Updated just now");
  } else if (age < 3600) {
    snprintf(buffer, buffer_size, "Updated %d min ago", age / 60);
  } else if (age < 86400) {
    snprintf(buffer, buffer_size, "Updated %d h ago", age / 3600);
  } else {
    snprintf(buffer, buffer_size, "Updated %d d ago", age / 86400);
  }
}

static void prv_format_coord(char *buffer, size_t buffer_size, const char *prefix, int32_t value_e4) {
  const int32_t magnitude = value_e4 < 0 ? -value_e4 : value_e4;
  snprintf(buffer, buffer_size, "%s %s%d.%04d", prefix, value_e4 < 0 ? "-" : "", (int)(magnitude / 10000),
           (int)(magnitude % 10000));
}

static void prv_draw_status(GContext *ctx, GRect bounds) {
  if (s_status.battery < 0) {
    snprintf(s_battery_text, sizeof(s_battery_text), "Unknown");
  } else {
    snprintf(s_battery_text, sizeof(s_battery_text), "%d%%", s_status.battery);
  }
  if (s_status.range_km < 0) {
    snprintf(s_range_text, sizeof(s_range_text), "Range: Unknown");
  } else {
    snprintf(s_range_text, sizeof(s_range_text), "Range: %d km", s_status.range_km);
  }
  snprintf(s_status_lock_text, sizeof(s_status_lock_text), "Lock: %s", prv_locked_text(s_status.locked));
  snprintf(s_climate_text, sizeof(s_climate_text), "Climate: %s", prv_on_off_text(s_status.climate));
  prv_format_age(s_age_text, sizeof(s_age_text));

  const GFont row_font = prv_row_font(bounds);
  int count = 0;
  s_lines[count++] = (DrawLine){.text = "Battery", .font = prv_small_font(),
                                .color = prv_color_secondary(), .gap_before = 0};
  s_lines[count++] = (DrawLine){.text = s_battery_text, .font = prv_primary_font(bounds),
                                .color = prv_color_accent(), .gap_before = 0};
  s_lines[count++] = (DrawLine){.text = s_range_text, .font = row_font, .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_section(bounds)};
  s_lines[count++] = (DrawLine){.text = s_status_lock_text, .font = row_font, .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_row(bounds)};
  s_lines[count++] = (DrawLine){.text = s_climate_text, .font = row_font, .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_row(bounds)};
  s_lines[count++] = (DrawLine){.text = s_age_text, .font = prv_small_font(),
                                .color = prv_color_secondary(),
                                .gap_before = (int8_t)prv_gap_section(bounds)};
  prv_draw_lines(ctx, bounds, s_lines, count);
}

static void prv_draw_second(GContext *ctx, GRect bounds) {
  snprintf(s_seat_text, sizeof(s_seat_text), "Seat heat: %s", prv_on_off_text(s_status.seat_heat));
  snprintf(s_wheel_text, sizeof(s_wheel_text), "Wheel heat: %s", prv_on_off_text(s_status.wheel_heat));
  snprintf(s_battery_heat_text, sizeof(s_battery_heat_text), "Battery heat: %s",
           prv_on_off_text(s_status.battery_heat));
  prv_format_age(s_age_text, sizeof(s_age_text));

  if (s_status.has_location) {
    prv_format_coord(s_lat_text, sizeof(s_lat_text), "Lat", s_status.latitude_e4);
    prv_format_coord(s_lon_text, sizeof(s_lon_text), "Lon", s_status.longitude_e4);
  } else {
    snprintf(s_lat_text, sizeof(s_lat_text), "Location: Unknown");
  }

  const GFont row_font = prv_row_font(bounds);
  int count = 0;
  s_lines[count++] = (DrawLine){.text = s_seat_text, .font = row_font, .color = prv_color_text(),
                                .gap_before = 0};
  s_lines[count++] = (DrawLine){.text = s_wheel_text, .font = row_font, .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_row(bounds)};
  s_lines[count++] = (DrawLine){.text = s_battery_heat_text, .font = row_font,
                                .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_row(bounds)};
  if (s_status.has_location) {
    s_lines[count++] = (DrawLine){.text = "Location", .font = prv_small_font(),
                                  .color = prv_color_secondary(),
                                  .gap_before = (int8_t)prv_gap_section(bounds)};
    s_lines[count++] = (DrawLine){.text = s_lat_text, .font = row_font, .color = prv_color_text(),
                                  .gap_before = 0};
    s_lines[count++] = (DrawLine){.text = s_lon_text, .font = row_font, .color = prv_color_text(),
                                  .gap_before = 0};
  } else {
    s_lines[count++] = (DrawLine){.text = s_lat_text, .font = row_font, .color = prv_color_text(),
                                  .gap_before = (int8_t)prv_gap_section(bounds)};
  }
  s_lines[count++] = (DrawLine){.text = s_age_text, .font = prv_small_font(),
                                .color = prv_color_secondary(),
                                .gap_before = (int8_t)prv_gap_section(bounds)};
  prv_draw_lines(ctx, bounds, s_lines, count);
}

static void prv_draw_loading(GContext *ctx, GRect bounds) {
  static const char *const frames[] = {"Loading", "Loading.", "Loading..", "Loading..."};
  s_lines[0] = (DrawLine){.text = frames[s_loading_dots % ARRAY_LENGTH(frames)],
                          .font = prv_title_font(bounds), .color = prv_color_text(), .gap_before = 0};
  s_lines[1] = (DrawLine){.text = "Checking car status", .font = prv_detail_font(bounds),
                          .color = prv_color_secondary(),
                          .gap_before = (int8_t)prv_gap_section(bounds)};
  prv_draw_lines(ctx, bounds, s_lines, 2);
}

static void prv_draw_page_dots(GContext *ctx, GRect bounds) {
  const bool round = PBL_IF_ROUND_ELSE(true, false);
  const int radius = bounds.size.w >= 240 ? 3 : 2;
  const int gap = radius * 6;
  const int cy = round ? bounds.size.h - bounds.size.h / 9 : bounds.size.h - 10;
  const int cx = bounds.size.w / 2;
  for (int i = 0; i < 2; i++) {
    const int x = cx + (i == 0 ? -gap / 2 : gap / 2);
    if (i == s_page) {
      graphics_context_set_fill_color(ctx, prv_color_text());
      graphics_fill_circle(ctx, GPoint(x, cy), radius);
    } else {
      graphics_context_set_stroke_color(ctx, prv_color_secondary());
      graphics_context_set_stroke_width(ctx, 1);
      graphics_draw_circle(ctx, GPoint(x, cy), radius);
    }
  }
}

static void prv_error_strings(int kind, const char **title, const char **fallback) {
  switch (kind) {
    case ERROR_WRONG_KEY:
      *title = "Wrong API key";
      *fallback = "Check the API key in settings";
      break;
    case ERROR_UNREACHABLE:
      *title = "Server unreachable";
      *fallback = "Check the server URL and connection";
      break;
    case ERROR_SERVER:
      *title = "Server error";
      *fallback = "Try again";
      break;
    case ERROR_PHONE:
      *title = "Phone not connected";
      *fallback = "Open the Pebble app";
      break;
    default:
      *title = "Request failed";
      *fallback = "Try again";
      break;
  }
}

static void prv_layer_update_proc(Layer *layer, GContext *ctx) {
  const GRect bounds = layer_get_bounds(layer);
  switch (s_state) {
    case SCREEN_LOADING:
      prv_draw_loading(ctx, bounds);
      return;
    case SCREEN_NOT_CONFIGURED:
      prv_draw_message(ctx, bounds, "Not configured", "Set the server URL and API key in the Pebble app");
      return;
    case SCREEN_ERROR: {
      const char *title;
      const char *fallback;
      prv_error_strings(s_error_kind, &title, &fallback);
      prv_draw_message(ctx, bounds, title, s_error_text[0] != '\0' ? s_error_text : fallback);
      return;
    }
    case SCREEN_READY:
      if (s_page == 0) {
        prv_draw_status(ctx, bounds);
      } else {
        prv_draw_second(ctx, bounds);
      }
      prv_draw_page_dots(ctx, bounds);
      return;
  }
}

static int prv_tuple_int(DictionaryIterator *iter, uint32_t key, int fallback) {
  Tuple *tuple = dict_find(iter, key);
  return tuple != NULL ? (int)tuple->value->int32 : fallback;
}

static void prv_inbox_received(DictionaryIterator *iter, void *context) {
  if (dict_find(iter, MESSAGE_KEY_JsReady) != NULL) {
    s_js_ready = true;
    prv_cancel_timer(&s_js_timeout_timer);
    if (s_state == SCREEN_LOADING && !s_request_sent) {
      prv_send_request();
    } else if (s_state == SCREEN_ERROR && s_error_kind == ERROR_PHONE) {
      prv_begin_refresh();
    }
    return;
  }

  Tuple *flags_tuple = dict_find(iter, MESSAGE_KEY_Flags);
  if (flags_tuple == NULL) {
    return;
  }
  const uint32_t flags = (uint32_t)flags_tuple->value->int32;
  const int state = flags & STATE_MASK;

  if (state == STATE_NOT_CONFIGURED) {
    prv_stop_loading_animation();
    prv_cancel_timer(&s_js_timeout_timer);
    prv_cancel_timer(&s_response_timeout_timer);
    s_state = SCREEN_NOT_CONFIGURED;
    s_page = 0;
    prv_mark_dirty();
    return;
  }

  if (state == STATE_ERROR) {
    const int kind = (flags >> ERROR_KIND_SHIFT) & ERROR_KIND_MASK;
    Tuple *text = dict_find(iter, MESSAGE_KEY_ErrorText);
    prv_set_error(kind <= ERROR_SERVER ? kind : ERROR_OTHER, text != NULL ? text->value->cstring : NULL);
    return;
  }

  if (state != STATE_OK) {
    return;
  }

  prv_reset_status();
  s_status.battery = prv_tuple_int(iter, MESSAGE_KEY_Battery, -1);
  s_status.range_km = prv_tuple_int(iter, MESSAGE_KEY_Range, -1);
  s_status.locked = prv_tuple_int(iter, MESSAGE_KEY_Locked, -1);
  s_status.climate = prv_tuple_int(iter, MESSAGE_KEY_Climate, -1);
  s_status.seat_heat = prv_tuple_int(iter, MESSAGE_KEY_SeatHeat, -1);
  s_status.wheel_heat = prv_tuple_int(iter, MESSAGE_KEY_WheelHeat, -1);
  s_status.battery_heat = prv_tuple_int(iter, MESSAGE_KEY_BatteryHeat, -1);
  s_status.has_location = (flags & FLAG_HAS_LOCATION) != 0;
  s_status.latitude_e4 = prv_tuple_int(iter, MESSAGE_KEY_Latitude, 0);
  s_status.longitude_e4 = prv_tuple_int(iter, MESSAGE_KEY_Longitude, 0);
  s_status.age_seconds = prv_tuple_int(iter, MESSAGE_KEY_Age, -1);
  s_status.received_at = time(NULL);
  s_status.unlock_allowed = (flags & FLAG_UNLOCK_ALLOWED) != 0;

  prv_stop_loading_animation();
  prv_cancel_timer(&s_js_timeout_timer);
  prv_cancel_timer(&s_response_timeout_timer);
  s_state = SCREEN_READY;
  prv_mark_dirty();
}

static void prv_inbox_dropped(AppMessageResult reason, void *context) {
  if (s_state == SCREEN_LOADING) {
    prv_set_error(ERROR_OTHER, "Response too large");
  }
}

static void prv_outbox_sent(DictionaryIterator *iter, void *context) {
}

static void prv_outbox_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
  if (s_state == SCREEN_LOADING && s_request_sent) {
    prv_set_error(ERROR_PHONE, "Could not send request");
  }
}

static void prv_up_click_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_state == SCREEN_READY && s_page > 0) {
    s_page--;
    prv_mark_dirty();
  }
}

static void prv_down_click_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_state == SCREEN_READY && s_page < 1) {
    s_page++;
    prv_mark_dirty();
  }
}

static void prv_select_click_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_state != SCREEN_LOADING) {
    prv_begin_refresh();
  }
}

static void prv_click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_UP, prv_up_click_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_down_click_handler);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_select_click_handler);
}

static void prv_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_layer, prv_layer_update_proc);
  layer_add_child(root, s_layer);
}

static void prv_window_unload(Window *window) {
  prv_stop_loading_animation();
  prv_cancel_timer(&s_js_timeout_timer);
  prv_cancel_timer(&s_response_timeout_timer);
  layer_destroy(s_layer);
  s_layer = NULL;
}

static void prv_init(void) {
  s_state = SCREEN_LOADING;
  s_page = 0;
  s_error_kind = ERROR_OTHER;
  s_error_text[0] = '\0';
  prv_reset_status();

  s_window = window_create();
  window_set_background_color(s_window, GColorBlack);
  window_set_click_config_provider(s_window, prv_click_config_provider);
  window_set_window_handlers(s_window, (WindowHandlers){
                                           .load = prv_window_load,
                                           .unload = prv_window_unload,
                                       });
  window_stack_push(s_window, true);

  app_message_register_inbox_received(prv_inbox_received);
  app_message_register_inbox_dropped(prv_inbox_dropped);
  app_message_register_outbox_sent(prv_outbox_sent);
  app_message_register_outbox_failed(prv_outbox_failed);
  app_message_open(INBOX_SIZE, OUTBOX_SIZE);

  prv_begin_refresh();
}

static void prv_deinit(void) {
  window_destroy(s_window);
}

int main(void) {
  prv_init();
  app_event_loop();
  prv_deinit();
}
