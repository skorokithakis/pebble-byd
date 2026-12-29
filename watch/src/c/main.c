#include <pebble.h>

// Aplite has 24 KB for code and heap, so keep the AppMessage buffers small.
#define INBOX_SIZE 144
#define OUTBOX_SIZE 48

#define MESSAGE_TEXT_SIZE 64
#define JS_READY_TIMEOUT_MS 10000
#define STATUS_RESPONSE_TIMEOUT_MS 55000
#define COMMAND_RESPONSE_TIMEOUT_MS 60000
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

enum CommandId {
  CMD_REFRESH = 0,
  CMD_LOCK = 1,
  CMD_UNLOCK = 2,
  CMD_CLIMATE_START = 3,
  CMD_CLIMATE_STOP = 4,
  CMD_SEAT_ON = 5,
  CMD_SEAT_OFF = 6,
  CMD_WHEEL_ON = 7,
  CMD_WHEEL_OFF = 8,
  CMD_BATTERY_HEAT_ON = 9,
  CMD_BATTERY_HEAT_OFF = 10,
  CMD_FIND_CAR = 11,
  CMD_FLASH_LIGHTS = 12,
  CMD_CLOSE_WINDOWS = 13,
};

enum ResultKind {
  RESULT_SUCCESS = 0,
  RESULT_FAILURE = 1,
  RESULT_UNKNOWN = 2,
  RESULT_NOT_SENT = 3,
};

typedef enum {
  SCREEN_LOADING,
  SCREEN_NOT_CONFIGURED,
  SCREEN_ERROR,
  SCREEN_READY,
  SCREEN_SENDING,
  SCREEN_RESULT,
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
  uint8_t command;
  const char *label;
} MenuItem;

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
  int config_id;
} CarStatus;

static Window *s_window;
static Layer *s_layer;
static Window *s_menu_window;
static Layer *s_menu_layer;
static Window *s_confirm_window;
static Layer *s_confirm_layer;

static ScreenState s_state;
static int s_page;
static int s_error_kind;
static char s_message_text[MESSAGE_TEXT_SIZE];
static CarStatus s_status;

static bool s_js_ready;
static bool s_status_request_pending;
static bool s_refresh_on_dismiss;
static int s_loading_dots;
static AppTimer *s_loading_timer;
static AppTimer *s_js_timeout_timer;
static AppTimer *s_status_timeout_timer;

static int s_request_id;
static int s_active_request_id;
static uint8_t s_command;
static uint8_t s_result_command;
static int s_result_kind;
static AppTimer *s_command_timeout_timer;

static MenuItem s_menu_items[14];
static int s_menu_count;
static int s_menu_selected;
static int s_selection_config_id;
static int s_confirm_choice;

static DrawLine s_lines[8];
static uint16_t s_line_heights[8];
static char s_battery_text[16];
static char s_lock_text[24];
static char s_range_text[24];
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
  s_status.config_id = 0;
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
  prv_cancel_timer(&s_status_timeout_timer);
  s_status_request_pending = false;
  s_state = SCREEN_ERROR;
  s_error_kind = kind;
  prv_copy_text(s_message_text, sizeof(s_message_text), text);
  s_page = 0;
  prv_mark_dirty();
}

static void prv_js_timeout(void *context) {
  s_js_timeout_timer = NULL;
  if (s_state == SCREEN_LOADING && !s_status_request_pending) {
    prv_set_error(ERROR_PHONE, "Open the Pebble app");
  }
}

static void prv_status_timeout(void *context) {
  s_status_timeout_timer = NULL;
  if (!s_status_request_pending) {
    return;
  }
  s_status_request_pending = false;
  if (s_state == SCREEN_RESULT) {
    s_refresh_on_dismiss = true;
    return;
  }
  if (s_state == SCREEN_LOADING) {
    prv_set_error(ERROR_PHONE, "No response from phone");
  }
}

static void prv_send_status_request(void) {
  prv_cancel_timer(&s_status_timeout_timer);
  s_status_request_pending = true;
  s_status_timeout_timer = app_timer_register(STATUS_RESPONSE_TIMEOUT_MS, prv_status_timeout, NULL);

  DictionaryIterator *iter;
  AppMessageResult result = app_message_outbox_begin(&iter);
  if (result == APP_MSG_OK) {
    int request = 1;
    dict_write_int(iter, MESSAGE_KEY_Request, &request, sizeof(request), true);
    result = app_message_outbox_send();
  }
  if (result != APP_MSG_OK) {
    prv_cancel_timer(&s_status_timeout_timer);
    s_status_request_pending = false;
    if (s_state == SCREEN_LOADING) {
      prv_set_error(ERROR_PHONE, "Could not send request");
    } else if (s_state == SCREEN_RESULT) {
      s_refresh_on_dismiss = true;
    }
  }
}

static void prv_begin_refresh(void) {
  prv_cancel_timer(&s_js_timeout_timer);
  prv_cancel_timer(&s_status_timeout_timer);
  s_status_request_pending = false;
  s_refresh_on_dismiss = false;
  s_state = SCREEN_LOADING;
  s_message_text[0] = '\0';
  prv_start_loading_animation();
  prv_mark_dirty();

  if (s_js_ready) {
    prv_send_status_request();
  } else {
    s_js_timeout_timer = app_timer_register(JS_READY_TIMEOUT_MS, prv_js_timeout, NULL);
  }
}

static void prv_request_status_background(void) {
  if (s_status_request_pending) {
    return;
  }
  if (!s_js_ready) {
    s_refresh_on_dismiss = true;
    return;
  }
  prv_send_status_request();
}

static GFont prv_battery_font(GRect bounds) {
  (void)bounds;
  return fonts_get_system_font(FONT_KEY_BITHAM_42_BOLD);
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

static GFont prv_lock_font(GRect bounds) {
  return fonts_get_system_font(bounds.size.w >= 190 ? FONT_KEY_GOTHIC_28_BOLD : FONT_KEY_GOTHIC_18_BOLD);
}

static GFont prv_row_font(GRect bounds) {
  return fonts_get_system_font(bounds.size.w >= 190 ? FONT_KEY_GOTHIC_24 : FONT_KEY_GOTHIC_14);
}

static GFont prv_age_font(GRect bounds) {
  return fonts_get_system_font(bounds.size.w >= 190 ? FONT_KEY_GOTHIC_18 : FONT_KEY_GOTHIC_14);
}

static GFont prv_hint_font(void) {
  return fonts_get_system_font(FONT_KEY_GOTHIC_14);
}

static GFont prv_detail_font(GRect bounds) {
  return fonts_get_system_font(bounds.size.w >= 190 ? FONT_KEY_GOTHIC_18 : FONT_KEY_GOTHIC_14);
}

static int prv_gap_section(GRect bounds) {
  if (bounds.size.w >= 240) {
    return 8;
  }
  if (bounds.size.w >= 190) {
    return 6;
  }
  return 4;
}

static int prv_gap_row(GRect bounds) {
  return bounds.size.w >= 190 ? 2 : 0;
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
        .color = prv_color_text(),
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
  return "Lock unknown";
}

static const char *prv_on_off_text(int value) {
  if (value == 1) {
    return "on";
  }
  if (value == 0) {
    return "off";
  }
  return "unknown";
}

static void prv_format_age(char *buffer, size_t buffer_size) {
  if (s_status.age_seconds < 0) {
    snprintf(buffer, buffer_size, "Updated unknown");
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
  const GFont lock_font = prv_lock_font(bounds);
  if (s_status.battery < 0) {
    snprintf(s_battery_text, sizeof(s_battery_text), "Unknown");
  } else {
    snprintf(s_battery_text, sizeof(s_battery_text), "%d%%", s_status.battery);
  }
  snprintf(s_lock_text, sizeof(s_lock_text), "%s", prv_locked_text(s_status.locked));
  if (s_status.range_km < 0) {
    snprintf(s_range_text, sizeof(s_range_text), "Range unknown");
  } else {
    snprintf(s_range_text, sizeof(s_range_text), "Range %d km", s_status.range_km);
  }
  snprintf(s_climate_text, sizeof(s_climate_text), "Climate %s", prv_on_off_text(s_status.climate));
  prv_format_age(s_age_text, sizeof(s_age_text));

  const GFont row_font = prv_row_font(bounds);
  int count = 0;
  s_lines[count++] = (DrawLine){.text = s_battery_text,
                                .font = s_status.battery < 0 ? lock_font : prv_battery_font(bounds),
                                .color = prv_color_accent(), .gap_before = 0};
  s_lines[count++] = (DrawLine){.text = s_lock_text, .font = lock_font, .color = prv_color_text(),
                                .gap_before = 0};
  s_lines[count++] = (DrawLine){.text = s_range_text, .font = row_font, .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_section(bounds)};
  s_lines[count++] = (DrawLine){.text = s_climate_text, .font = row_font, .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_row(bounds)};
  s_lines[count++] = (DrawLine){.text = s_age_text, .font = prv_age_font(bounds),
                                .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_section(bounds)};
  s_lines[count++] = (DrawLine){.text = "Select: actions", .font = prv_hint_font(),
                                .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_row(bounds)};
  prv_draw_lines(ctx, bounds, s_lines, count);
}

static void prv_draw_second(GContext *ctx, GRect bounds) {
  snprintf(s_seat_text, sizeof(s_seat_text), "Seat heat %s", prv_on_off_text(s_status.seat_heat));
  snprintf(s_wheel_text, sizeof(s_wheel_text), "Wheel heat %s", prv_on_off_text(s_status.wheel_heat));
  snprintf(s_battery_heat_text, sizeof(s_battery_heat_text), "Battery heat %s",
           prv_on_off_text(s_status.battery_heat));
  prv_format_age(s_age_text, sizeof(s_age_text));

  if (s_status.has_location) {
    prv_format_coord(s_lat_text, sizeof(s_lat_text), "Lat", s_status.latitude_e4);
    prv_format_coord(s_lon_text, sizeof(s_lon_text), "Lon", s_status.longitude_e4);
  } else {
    snprintf(s_lat_text, sizeof(s_lat_text), "Location unknown");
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
    s_lines[count++] = (DrawLine){.text = s_lat_text, .font = row_font, .color = prv_color_text(),
                                  .gap_before = (int8_t)prv_gap_section(bounds)};
    s_lines[count++] = (DrawLine){.text = s_lon_text, .font = row_font, .color = prv_color_text(),
                                  .gap_before = 0};
  } else {
    s_lines[count++] = (DrawLine){.text = s_lat_text, .font = row_font, .color = prv_color_text(),
                                  .gap_before = (int8_t)prv_gap_section(bounds)};
  }
  s_lines[count++] = (DrawLine){.text = s_age_text, .font = prv_age_font(bounds),
                                .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_section(bounds)};
  s_lines[count++] = (DrawLine){.text = "Select: actions", .font = prv_hint_font(),
                                .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_row(bounds)};
  prv_draw_lines(ctx, bounds, s_lines, count);
}

static void prv_draw_loading(GContext *ctx, GRect bounds) {
  static const char *const frames[] = {"Loading", "Loading.", "Loading..", "Loading..."};
  s_lines[0] = (DrawLine){.text = frames[s_loading_dots % ARRAY_LENGTH(frames)],
                          .font = prv_title_font(bounds), .color = prv_color_text(), .gap_before = 0};
  s_lines[1] = (DrawLine){.text = "Checking car status", .font = prv_detail_font(bounds),
                          .color = prv_color_text(),
                          .gap_before = (int8_t)prv_gap_section(bounds)};
  prv_draw_lines(ctx, bounds, s_lines, 2);
}

static const char *prv_command_label(uint8_t command) {
  switch (command) {
    case CMD_LOCK:
      return "Lock";
    case CMD_UNLOCK:
      return "Unlock";
    case CMD_CLIMATE_START:
      return "Start climate";
    case CMD_CLIMATE_STOP:
      return "Stop climate";
    case CMD_SEAT_ON:
      return "Seat heat on";
    case CMD_SEAT_OFF:
      return "Seat heat off";
    case CMD_WHEEL_ON:
      return "Wheel heat on";
    case CMD_WHEEL_OFF:
      return "Wheel heat off";
    case CMD_BATTERY_HEAT_ON:
      return "Battery heat on";
    case CMD_BATTERY_HEAT_OFF:
      return "Battery heat off";
    case CMD_FIND_CAR:
      return "Find car";
    case CMD_FLASH_LIGHTS:
      return "Flash lights";
    case CMD_CLOSE_WINDOWS:
      return "Close windows";
    default:
      return "Command";
  }
}

static void prv_draw_sending(GContext *ctx, GRect bounds) {
  s_lines[0] = (DrawLine){.text = "Sending...", .font = prv_title_font(bounds),
                          .color = prv_color_text(), .gap_before = 0};
  s_lines[1] = (DrawLine){.text = prv_command_label(s_command), .font = prv_detail_font(bounds),
                          .color = prv_color_text(),
                          .gap_before = (int8_t)prv_gap_section(bounds)};
  prv_draw_lines(ctx, bounds, s_lines, 2);
}

static void prv_draw_result(GContext *ctx, GRect bounds) {
  const char *title;
  const char *detail;
  switch (s_result_kind) {
    case RESULT_SUCCESS:
      title = "Done";
      detail = prv_command_label(s_result_command);
      break;
    case RESULT_FAILURE:
      title = "Failed";
      detail = s_message_text[0] != '\0' ? s_message_text : "Command failed";
      break;
    case RESULT_UNKNOWN:
      title = "Result unknown";
      detail = "Check the car before retrying";
      break;
    case RESULT_NOT_SENT:
    default:
      title = "Not sent";
      detail = s_message_text[0] != '\0' ? s_message_text : "Command not sent";
      break;
  }

  int count = 0;
  s_lines[count++] = (DrawLine){.text = title, .font = prv_title_font(bounds),
                                .color = prv_color_text(), .gap_before = 0};
  s_lines[count++] = (DrawLine){.text = detail, .font = prv_detail_font(bounds),
                                .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_section(bounds)};
  s_lines[count++] = (DrawLine){.text = "Select: continue", .font = prv_hint_font(),
                                .color = prv_color_text(),
                                .gap_before = (int8_t)prv_gap_section(bounds)};
  prv_draw_lines(ctx, bounds, s_lines, count);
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
      graphics_context_set_stroke_color(ctx, prv_color_text());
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
      prv_draw_message(ctx, bounds, title, s_message_text[0] != '\0' ? s_message_text : fallback);
      return;
    }
    case SCREEN_SENDING:
      prv_draw_sending(ctx, bounds);
      return;
    case SCREEN_RESULT:
      prv_draw_result(ctx, bounds);
      return;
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

static void prv_handle_status_message(DictionaryIterator *iter, uint32_t flags) {
  const int state = flags & STATE_MASK;
  prv_cancel_timer(&s_status_timeout_timer);
  s_status_request_pending = false;

  if (state == STATE_NOT_CONFIGURED) {
    if (s_state == SCREEN_RESULT) {
      s_refresh_on_dismiss = true;
      return;
    }
    if (s_state == SCREEN_SENDING) {
      return;
    }
    prv_stop_loading_animation();
    s_state = SCREEN_NOT_CONFIGURED;
    s_page = 0;
    prv_mark_dirty();
    return;
  }

  if (state == STATE_ERROR) {
    const int kind = (flags >> ERROR_KIND_SHIFT) & ERROR_KIND_MASK;
    if (s_state == SCREEN_RESULT) {
      s_refresh_on_dismiss = true;
      return;
    }
    if (s_state == SCREEN_SENDING) {
      return;
    }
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
  s_status.config_id = prv_tuple_int(iter, MESSAGE_KEY_ConfigId, 0);

  if (s_state == SCREEN_RESULT) {
    s_refresh_on_dismiss = false;
    return;
  }
  if (s_state == SCREEN_SENDING) {
    return;
  }

  prv_stop_loading_animation();
  s_state = SCREEN_READY;
  prv_mark_dirty();
}

static void prv_vibrate_result(int kind) {
  if (kind == RESULT_SUCCESS) {
    vibes_short_pulse();
  } else if (kind == RESULT_UNKNOWN) {
    vibes_long_pulse();
  } else {
    vibes_double_pulse();
  }
}

static void prv_finish_command(int kind, const char *text) {
  prv_cancel_timer(&s_command_timeout_timer);
  s_active_request_id = 0;
  s_result_kind = kind;
  s_result_command = s_command;
  prv_copy_text(s_message_text, sizeof(s_message_text), text);
  s_state = SCREEN_RESULT;
  prv_vibrate_result(kind);
  prv_mark_dirty();
  prv_request_status_background();
}

static void prv_command_timeout(void *context) {
  s_command_timeout_timer = NULL;
  if (s_state == SCREEN_SENDING && s_active_request_id != 0) {
    prv_finish_command(RESULT_UNKNOWN, "");
  }
}

static void prv_start_command(uint8_t command, int config_id) {
  if (s_state == SCREEN_SENDING || s_active_request_id != 0) {
    return;
  }
  s_command = command;
  s_request_id++;
  if (s_request_id <= 0) {
    s_request_id = 1;
  }
  s_active_request_id = s_request_id;
  s_message_text[0] = '\0';
  s_state = SCREEN_SENDING;
  prv_cancel_timer(&s_command_timeout_timer);
  s_command_timeout_timer =
      app_timer_register(COMMAND_RESPONSE_TIMEOUT_MS, prv_command_timeout, NULL);
  prv_mark_dirty();

  DictionaryIterator *iter;
  AppMessageResult result = app_message_outbox_begin(&iter);
  if (result == APP_MSG_OK) {
    int command_value = (int)command;
    int request_id = s_active_request_id;
    int config_id_value = config_id;
    dict_write_int(iter, MESSAGE_KEY_Command, &command_value, sizeof(command_value), true);
    dict_write_int(iter, MESSAGE_KEY_RequestId, &request_id, sizeof(request_id), true);
    dict_write_int(iter, MESSAGE_KEY_ConfigId, &config_id_value, sizeof(config_id_value), true);
    result = app_message_outbox_send();
  }
  if (result != APP_MSG_OK) {
    prv_finish_command(RESULT_UNKNOWN, "");
  }
}

static void prv_handle_command_result(DictionaryIterator *iter) {
  const int request_id = prv_tuple_int(iter, MESSAGE_KEY_RequestId, -1);
  if (s_state != SCREEN_SENDING || request_id != s_active_request_id) {
    return;
  }
  int kind = prv_tuple_int(iter, MESSAGE_KEY_Result, RESULT_FAILURE);
  if (kind < RESULT_SUCCESS || kind > RESULT_NOT_SENT) {
    kind = RESULT_FAILURE;
  }
  Tuple *text = dict_find(iter, MESSAGE_KEY_ResultText);
  prv_finish_command(kind, text != NULL ? text->value->cstring : NULL);
}

static void prv_handle_settings_changed(void) {
  if (s_confirm_window != NULL && window_stack_contains_window(s_confirm_window)) {
    window_stack_remove(s_confirm_window, false);
  }
  if (s_menu_window != NULL && window_stack_contains_window(s_menu_window)) {
    window_stack_remove(s_menu_window, false);
  }
  s_selection_config_id = 0;
  if (s_state == SCREEN_SENDING || s_state == SCREEN_RESULT) {
    return;
  }
  prv_begin_refresh();
}

static void prv_inbox_received(DictionaryIterator *iter, void *context) {
  if (dict_find(iter, MESSAGE_KEY_JsReady) != NULL) {
    s_js_ready = true;
    prv_cancel_timer(&s_js_timeout_timer);
    if (s_state == SCREEN_LOADING && !s_status_request_pending) {
      prv_send_status_request();
    } else if (s_state == SCREEN_ERROR && s_error_kind == ERROR_PHONE) {
      prv_begin_refresh();
    }
    return;
  }

  if (dict_find(iter, MESSAGE_KEY_SettingsChanged) != NULL) {
    prv_handle_settings_changed();
    return;
  }

  if (dict_find(iter, MESSAGE_KEY_Result) != NULL) {
    prv_handle_command_result(iter);
    return;
  }

  Tuple *flags_tuple = dict_find(iter, MESSAGE_KEY_Flags);
  if (flags_tuple != NULL) {
    prv_handle_status_message(iter, (uint32_t)flags_tuple->value->int32);
  }
}

static void prv_inbox_dropped(AppMessageResult reason, void *context) {
  if (s_state == SCREEN_LOADING) {
    prv_set_error(ERROR_OTHER, "Response too large");
  } else if (s_state == SCREEN_SENDING) {
    prv_finish_command(RESULT_UNKNOWN, "");
  } else if (s_state == SCREEN_RESULT && s_status_request_pending) {
    prv_cancel_timer(&s_status_timeout_timer);
    s_status_request_pending = false;
    s_refresh_on_dismiss = true;
  }
}

static void prv_outbox_sent(DictionaryIterator *iter, void *context) {
}

static void prv_outbox_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
  if (s_state == SCREEN_SENDING && s_active_request_id != 0) {
    prv_finish_command(RESULT_UNKNOWN, "");
  } else if (s_state == SCREEN_LOADING && s_status_request_pending) {
    prv_set_error(ERROR_PHONE, "Could not send request");
  } else if (s_state == SCREEN_RESULT && s_status_request_pending) {
    prv_cancel_timer(&s_status_timeout_timer);
    s_status_request_pending = false;
    s_refresh_on_dismiss = true;
  }
}

static void prv_dismiss_result(void) {
  if (s_state != SCREEN_RESULT) {
    return;
  }
  if (s_status_request_pending) {
    s_state = SCREEN_LOADING;
    s_page = 0;
    prv_start_loading_animation();
    prv_mark_dirty();
  } else if (s_refresh_on_dismiss) {
    prv_begin_refresh();
  } else {
    s_state = SCREEN_READY;
    s_page = 0;
    prv_mark_dirty();
  }
}

static void prv_menu_add(uint8_t command, const char *label) {
  if (s_menu_count < (int)ARRAY_LENGTH(s_menu_items)) {
    s_menu_items[s_menu_count].command = command;
    s_menu_items[s_menu_count].label = label;
    s_menu_count++;
  }
}

static void prv_build_menu_items(void) {
  s_menu_count = 0;
  prv_menu_add(CMD_REFRESH, "Refresh status");
  prv_menu_add(CMD_LOCK, "Lock");
  if (s_status.unlock_allowed) {
    prv_menu_add(CMD_UNLOCK, "Unlock");
  }
  prv_menu_add(CMD_CLIMATE_START, "Start climate");
  prv_menu_add(CMD_CLIMATE_STOP, "Stop climate");
  prv_menu_add(CMD_SEAT_ON, "Seat heat on");
  prv_menu_add(CMD_SEAT_OFF, "Seat heat off");
  prv_menu_add(CMD_WHEEL_ON, "Wheel heat on");
  prv_menu_add(CMD_WHEEL_OFF, "Wheel heat off");
  prv_menu_add(CMD_BATTERY_HEAT_ON, "Battery heat on");
  prv_menu_add(CMD_BATTERY_HEAT_OFF, "Battery heat off");
  prv_menu_add(CMD_FIND_CAR, "Find car");
  prv_menu_add(CMD_FLASH_LIGHTS, "Flash lights");
  prv_menu_add(CMD_CLOSE_WINDOWS, "Close windows");
}

static void prv_open_confirm_unlock(void);

static void prv_menu_update_proc(Layer *layer, GContext *ctx) {
  const GRect bounds = layer_get_bounds(layer);
  const GRect content = prv_content_rect(bounds);
  const GFont font = prv_row_font(bounds);
  const int visible_rows = 5;
  const int row_height = bounds.size.w >= 190 ? 34 : 21;
  const int text_shift = bounds.size.w >= 190 ? 5 : 2;
  int first = s_menu_selected - visible_rows / 2;
  const int max_first = s_menu_count - visible_rows;
  if (first > max_first) {
    first = max_first;
  }
  if (first < 0) {
    first = 0;
  }
  int rows = s_menu_count - first;
  if (rows > visible_rows) {
    rows = visible_rows;
  }
  const int total_height = rows * row_height;
  int y = content.origin.y + (content.size.h - total_height) / 2;
  for (int i = 0; i < rows; i++) {
    const int index = first + i;
    const char *label = s_menu_items[index].label;
    const GRect measure_box = GRect(0, 0, content.size.w, 4096);
    const GSize size = graphics_text_layout_get_content_size(
        label, font, measure_box, GTextOverflowModeWordWrap, GTextAlignmentCenter);
    const int row_y = y + i * row_height;
    if (index == s_menu_selected) {
      graphics_context_set_fill_color(ctx, prv_color_accent());
      graphics_fill_rect(ctx, GRect(content.origin.x, row_y, content.size.w, row_height), 4, GCornersAll);
      graphics_context_set_text_color(ctx, GColorBlack);
    } else {
      graphics_context_set_text_color(ctx, prv_color_text());
    }
    const int text_y = row_y + (row_height - size.h) / 2 - text_shift;
    graphics_draw_text(ctx, label, font, GRect(content.origin.x, text_y, content.size.w, size.h),
                       GTextOverflowModeWordWrap, GTextAlignmentCenter, NULL);
  }
}

static void prv_menu_mark_dirty(void) {
  if (s_menu_layer != NULL) {
    layer_mark_dirty(s_menu_layer);
  }
}

static void prv_menu_up_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_menu_selected > 0) {
    s_menu_selected--;
    prv_menu_mark_dirty();
  }
}

static void prv_menu_down_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_menu_selected + 1 < s_menu_count) {
    s_menu_selected++;
    prv_menu_mark_dirty();
  }
}

static void prv_menu_select_current(void) {
  if (s_menu_selected < 0 || s_menu_selected >= s_menu_count) {
    return;
  }
  const uint8_t command = s_menu_items[s_menu_selected].command;
  if (command == CMD_REFRESH) {
    window_stack_remove(s_menu_window, false);
    prv_begin_refresh();
  } else if (command == CMD_UNLOCK) {
    prv_open_confirm_unlock();
  } else {
    window_stack_remove(s_menu_window, false);
    prv_start_command(command, s_selection_config_id);
  }
}

static void prv_menu_select_handler(ClickRecognizerRef recognizer, void *context) {
  prv_menu_select_current();
}

static void prv_menu_click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_UP, prv_menu_up_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_menu_down_handler);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_menu_select_handler);
}

static void prv_menu_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_menu_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_menu_layer, prv_menu_update_proc);
  layer_add_child(root, s_menu_layer);
}

static void prv_menu_window_unload(Window *window) {
  if (s_menu_layer != NULL) {
    layer_destroy(s_menu_layer);
    s_menu_layer = NULL;
  }
}

static void prv_open_menu(void) {
  if (s_state != SCREEN_READY) {
    return;
  }
  // Capture the status ID here so a status arriving later cannot renew an old selection.
  s_selection_config_id = s_status.config_id;
  prv_build_menu_items();
  s_menu_selected = 0;
  if (s_menu_window == NULL) {
    s_menu_window = window_create();
    window_set_background_color(s_menu_window, GColorBlack);
    window_set_click_config_provider(s_menu_window, prv_menu_click_config_provider);
    window_set_window_handlers(s_menu_window, (WindowHandlers){
                                                   .load = prv_menu_window_load,
                                                   .unload = prv_menu_window_unload,
                                               });
  }
  window_stack_push(s_menu_window, true);
}

static void prv_confirm_update_proc(Layer *layer, GContext *ctx) {
  const GRect bounds = layer_get_bounds(layer);
  const GRect content = prv_content_rect(bounds);
  const GFont title_font = prv_title_font(bounds);
  const GFont option_font = prv_lock_font(bounds);
  const char *title = "Unlock car?";
  const char *options[2] = {"Cancel", "Unlock"};
  const GRect measure_box = GRect(0, 0, content.size.w, 4096);
  const int title_height = graphics_text_layout_get_content_size(
                               title, title_font, measure_box, GTextOverflowModeWordWrap, GTextAlignmentCenter)
                               .h;
  const int option_height = graphics_text_layout_get_content_size(
                                options[0], option_font, measure_box, GTextOverflowModeWordWrap,
                                GTextAlignmentCenter)
                                .h;
  const int option_box_height = option_height + 6;
  const int gap = prv_gap_section(bounds);
  const int text_shift = bounds.size.w >= 190 ? 5 : 3;
  const int total = title_height + gap + option_box_height + prv_gap_row(bounds) + option_box_height;
  int y = content.origin.y + (content.size.h - total) / 2;
  if (y < content.origin.y) {
    y = content.origin.y;
  }

  graphics_context_set_text_color(ctx, prv_color_text());
  graphics_draw_text(ctx, title, title_font, GRect(content.origin.x, y, content.size.w, title_height),
                     GTextOverflowModeWordWrap, GTextAlignmentCenter, NULL);
  y += title_height + gap;

  for (int i = 0; i < 2; i++) {
    const GRect bar = GRect(content.origin.x, y, content.size.w, option_box_height);
    if (i == s_confirm_choice) {
      graphics_context_set_fill_color(ctx, prv_color_accent());
      graphics_fill_rect(ctx, bar, 4, GCornersAll);
      graphics_context_set_text_color(ctx, GColorBlack);
    } else {
      graphics_context_set_text_color(ctx, prv_color_text());
    }
    graphics_draw_text(ctx, options[i], option_font,
                       GRect(content.origin.x, y + 3 - text_shift, content.size.w, option_height),
                       GTextOverflowModeWordWrap, GTextAlignmentCenter, NULL);
    y += option_box_height + prv_gap_row(bounds);
  }
}

static void prv_confirm_mark_dirty(void) {
  if (s_confirm_layer != NULL) {
    layer_mark_dirty(s_confirm_layer);
  }
}

static void prv_confirm_up_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_confirm_choice != 0) {
    s_confirm_choice = 0;
    prv_confirm_mark_dirty();
  }
}

static void prv_confirm_down_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_confirm_choice != 1) {
    s_confirm_choice = 1;
    prv_confirm_mark_dirty();
  }
}

static void prv_confirm_select_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_confirm_choice == 1) {
    window_stack_remove(s_confirm_window, false);
    window_stack_remove(s_menu_window, false);
    prv_start_command(CMD_UNLOCK, s_selection_config_id);
  } else {
    window_stack_remove(s_confirm_window, false);
  }
}

static void prv_confirm_click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_UP, prv_confirm_up_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_confirm_down_handler);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_confirm_select_handler);
}

static void prv_confirm_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_confirm_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_confirm_layer, prv_confirm_update_proc);
  layer_add_child(root, s_confirm_layer);
}

static void prv_confirm_window_unload(Window *window) {
  if (s_confirm_layer != NULL) {
    layer_destroy(s_confirm_layer);
    s_confirm_layer = NULL;
  }
}

static void prv_open_confirm_unlock(void) {
  s_confirm_choice = 0;
  if (s_confirm_window == NULL) {
    s_confirm_window = window_create();
    window_set_background_color(s_confirm_window, GColorBlack);
    window_set_click_config_provider(s_confirm_window, prv_confirm_click_config_provider);
    window_set_window_handlers(s_confirm_window, (WindowHandlers){
                                                     .load = prv_confirm_window_load,
                                                     .unload = prv_confirm_window_unload,
                                                 });
  }
  window_stack_push(s_confirm_window, true);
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
  if (s_state == SCREEN_READY) {
    prv_open_menu();
  } else if (s_state == SCREEN_RESULT) {
    prv_dismiss_result();
  } else if (s_state == SCREEN_ERROR || s_state == SCREEN_NOT_CONFIGURED) {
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
  prv_cancel_timer(&s_status_timeout_timer);
  prv_cancel_timer(&s_command_timeout_timer);
  layer_destroy(s_layer);
  s_layer = NULL;
}

static void prv_init(void) {
  s_state = SCREEN_LOADING;
  s_page = 0;
  s_error_kind = ERROR_OTHER;
  s_message_text[0] = '\0';
  time_t request_time = 0;
  uint16_t request_ms = 0;
  time_ms(&request_time, &request_ms);
  s_request_id = (int)request_time + (int)request_ms;
  if (s_request_id <= 0) {
    s_request_id = 1;
  }
  s_active_request_id = 0;
  s_result_kind = RESULT_FAILURE;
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
  if (s_confirm_window != NULL) {
    window_destroy(s_confirm_window);
  }
  if (s_menu_window != NULL) {
    window_destroy(s_menu_window);
  }
  window_destroy(s_window);
}

int main(void) {
  prv_init();
  app_event_loop();
  prv_deinit();
}
