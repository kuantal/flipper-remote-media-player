/**
 * Remote Media Player - Flipper Zero App
 *
 * Controls PC media players over Bluetooth (BLE serial).
 * Displays song title, artist, and album art on Flipper screen.
 *
 * Protocol (PC → Flipper):
 *   T:<title>\n       - Track title
 *   R:<artist>\n      - Artist name
 *   S:1\n / S:0\n     - Playing / Paused
 *   IA:<288hex>\n     - Album art XBM, rows 0-23 (144 bytes as hex)
 *   IB:<288hex>\n     - Album art XBM, rows 24-47 (144 bytes as hex)
 *
 * Protocol (Flipper → PC):
 *   C:PP\n   - Toggle Play/Pause
 *   C:NX\n   - Next track
 *   C:PV\n   - Previous track
 *   C:VU\n   - Volume up
 *   C:VD\n   - Volume down
 *
 * Art format: 48×48 pixels, XBM (1 bit/pixel, LSB first per byte, 1=black).
 * Transmitted in two halves (IA = rows 0-23, IB = rows 24-47) to stay within
 * the BLE serial packet limit (~486 bytes).
 */

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_bt.h>
#include <bt/bt_service/bt.h>
#include <gui/gui.h>
#include <gui/elements.h>
#include <notification/notification_messages.h>
#include <input/input.h>
#include <stdlib.h>
#include <string.h>
#include "helpers/ble_serial.h"

#define TAG "RemoteMedia"

/* ── dimensions ─────────────────────────────────────────────── */
#define ART_WIDTH      48
#define ART_HEIGHT     48
#define ART_BYTES      ((ART_WIDTH * ART_HEIGHT) / 8) /* 288 */
#define ART_HALF_BYTES (ART_BYTES / 2)                /* 144 */
#define ART_HALF_HEX   (ART_HALF_BYTES * 2)           /* 288 hex chars */

/* ── display layout ─────────────────────────────────────────── */
#define SCREEN_W   128
#define SCREEN_H   64
#define TEXT_X     51   /* text area starts after the 48 px art + 3 px gap */
#define TEXT_W     (SCREEN_W - TEXT_X) /* 77 px */
#define SEP_Y      50   /* separator line */
#define STATUS_Y   63   /* baseline for status text */
#define ICON_Y     53   /* top of play/pause icon in status bar */
#define ICON_X     2
#define STATUS_TXT_X 18 /* text start in status bar */

/* ── scrolling ───────────────────────────────────────────────── */
#define DISPLAY_CHARS      12  /* chars visible in text area (FontSecondary ~6 px/char) */
#define SCROLL_PAUSE_TICKS  6  /* extra ticks at end before reset */

/* ── BLE ─────────────────────────────────────────────────────── */
#define BT_BUFFER_SIZE    512
#define TITLE_MAX_LEN     64
#define ARTIST_MAX_LEN    64
#define RX_LINE_BUF_SIZE  340 /* "IA:" + 288 hex + null = 292 max */

/* ── connection timeout (seconds) ───────────────────────────── */
#define CONN_TIMEOUT_S 10

/* ═══════════════════ App state ════════════════════════════════ */
typedef struct {
    /* Media state */
    char    title[TITLE_MAX_LEN];
    char    artist[ARTIST_MAX_LEN];
    bool    is_playing;
    bool    connected;
    uint8_t art[ART_BYTES];
    bool    has_art;

    /* BLE RX line accumulation */
    uint8_t rx_line_buf[RX_LINE_BUF_SIZE];
    size_t  rx_line_pos;

    /* Scrolling tick counters */
    int32_t title_scroll_tick;
    int32_t artist_scroll_tick;

    /* Connection watchdog */
    uint32_t last_rx_ts;

    /* Furi infrastructure */
    FuriMessageQueue*      event_queue;
    ViewPort*              view_port;
    Gui*                   gui;
    Bt*                    bt;
    FuriHalBleProfileBase* ble_serial_profile;
    FuriTimer*             tick_timer;
    NotificationApp*       notification;
} RemoteMediaPlayerApp;

/* ═══════════════════ Utilities ════════════════════════════════ */

static uint8_t hex_nibble(char c) {
    if(c >= '0' && c <= '9') return (uint8_t)(c - '0');
    if(c >= 'a' && c <= 'f') return (uint8_t)(c - 'a' + 10);
    if(c >= 'A' && c <= 'F') return (uint8_t)(c - 'A' + 10);
    return 0;
}

static void hex_to_bytes(const char* hex, uint8_t* out, size_t out_len) {
    for(size_t i = 0; i < out_len; i++) {
        out[i] = (uint8_t)((hex_nibble(hex[2 * i]) << 4) | hex_nibble(hex[2 * i + 1]));
    }
}

/* Send a command string to the PC over BLE serial */
static void send_cmd(RemoteMediaPlayerApp* app, const char* cmd) {
    if(app->ble_serial_profile && app->connected) {
        ble_profile_serial_tx(
            app->ble_serial_profile, (uint8_t*)cmd, (uint16_t)strlen(cmd));
    }
}

/* ═══════════════════ Protocol parser ══════════════════════════ */

static void parse_line(RemoteMediaPlayerApp* app, const char* line, size_t len) {
    if(len < 2) return;

    if(line[1] == ':') {
        /* Single-char prefix: T:, R:, S: */
        const char* data = line + 2;
        size_t      dlen = len - 2;
        switch(line[0]) {
        case 'T': {
            size_t n = dlen < TITLE_MAX_LEN - 1 ? dlen : TITLE_MAX_LEN - 1;
            memcpy(app->title, data, n);
            app->title[n] = '\0';
            app->title_scroll_tick = 0;
            break;
        }
        case 'R': {
            size_t n = dlen < ARTIST_MAX_LEN - 1 ? dlen : ARTIST_MAX_LEN - 1;
            memcpy(app->artist, data, n);
            app->artist[n] = '\0';
            app->artist_scroll_tick = 0;
            break;
        }
        case 'S':
            app->is_playing = (dlen > 0 && data[0] == '1');
            break;
        default:
            break;
        }
    } else if(len >= 3 && line[2] == ':') {
        /* Two-char prefix: IA:, IB: */
        const char* data = line + 3;
        size_t      dlen = len - 3;
        if(line[0] == 'I') {
            if(line[1] == 'A' && dlen >= ART_HALF_HEX) {
                hex_to_bytes(data, app->art, ART_HALF_BYTES);
                app->has_art = false; /* wait for IB before marking complete */
            } else if(line[1] == 'B' && dlen >= ART_HALF_HEX) {
                hex_to_bytes(data, app->art + ART_HALF_BYTES, ART_HALF_BYTES);
                app->has_art = true;
            }
        }
    }
}

/* ═══════════════════ BLE callbacks ════════════════════════════ */

static uint16_t ble_rx_callback(SerialServiceEvent event, void* ctx) {
    RemoteMediaPlayerApp* app = ctx;
    if(event.event != SerialServiceEventTypeDataReceived) return 0;

    app->connected   = true;
    app->last_rx_ts  = furi_hal_rtc_get_timestamp();

    for(uint16_t i = 0; i < event.data.size; i++) {
        uint8_t c = event.data.buffer[i];
        if(c == '\n' || c == '\r') {
            if(app->rx_line_pos > 0) {
                app->rx_line_buf[app->rx_line_pos] = '\0';
                parse_line(app, (const char*)app->rx_line_buf, app->rx_line_pos);
                app->rx_line_pos = 0;
                view_port_update(app->view_port);
            }
        } else if(app->rx_line_pos < RX_LINE_BUF_SIZE - 1) {
            app->rx_line_buf[app->rx_line_pos++] = c;
        }
    }

    notification_message(app->notification, &sequence_display_backlight_on);
    return 0;
}

/* ═══════════════════ Scroll helpers ═══════════════════════════ */

/*
 * Fill `out` (size DISPLAY_CHARS+1) with the visible slice of `text`
 * according to `tick`.  When text fits, copies it verbatim.
 * When text is longer, slides a window from left to right then pauses.
 */
static void get_display_str(char* out, const char* text, int32_t tick) {
    int text_len = (int)strlen(text);
    if(text_len <= DISPLAY_CHARS) {
        memcpy(out, text, (size_t)text_len);
        out[text_len] = '\0';
        return;
    }
    int max_offset = text_len - DISPLAY_CHARS;
    int offset     = tick < max_offset ? tick : max_offset;
    memcpy(out, text + offset, DISPLAY_CHARS);
    out[DISPLAY_CHARS] = '\0';
}

/* ═══════════════════ Drawing helpers ══════════════════════════ */

static void draw_play_icon(Canvas* canvas, int x, int y) {
    /* Right-pointing filled triangle 7 wide × 9 tall */
    canvas_draw_line(canvas, x + 0, y + 0, x + 0, y + 8);
    canvas_draw_line(canvas, x + 1, y + 1, x + 1, y + 7);
    canvas_draw_line(canvas, x + 2, y + 2, x + 2, y + 6);
    canvas_draw_line(canvas, x + 3, y + 3, x + 3, y + 5);
    canvas_draw_dot(canvas, x + 4, y + 4);
}

static void draw_pause_icon(Canvas* canvas, int x, int y) {
    /* Two vertical bars 3 wide × 9 tall */
    canvas_draw_box(canvas, x + 0, y, 3, 9);
    canvas_draw_box(canvas, x + 5, y, 3, 9);
}

static void draw_music_note(Canvas* canvas, int cx, int cy) {
    /* Simple single music note */
    canvas_draw_disc(canvas, cx - 3, cy + 8, 4);           /* note head */
    canvas_draw_line(canvas, cx + 1, cy + 8, cx + 1, cy);  /* stem */
    canvas_draw_line(canvas, cx + 1, cy, cx + 9, cy + 3);  /* flag */
    canvas_draw_line(canvas, cx + 1, cy + 2, cx + 9, cy + 5);
}

/* ═══════════════════ Render callback ══════════════════════════ */

static void render_callback(Canvas* canvas, void* ctx) {
    RemoteMediaPlayerApp* app = (RemoteMediaPlayerApp*)ctx;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    /* ── Text area (title / artist) ─── */
    canvas_set_font(canvas, FontSecondary);

    char buf[DISPLAY_CHARS + 1];

    /* Title */
    get_display_str(buf, app->title, app->title_scroll_tick);
    canvas_draw_str(canvas, TEXT_X, 12, buf);

    /* Artist */
    get_display_str(buf, app->artist, app->artist_scroll_tick);
    canvas_draw_str(canvas, TEXT_X, 26, buf);

    /* ── Art area ─── */
    if(app->has_art) {
        canvas_draw_xbm(canvas, 0, 0, ART_WIDTH, ART_HEIGHT, app->art);
    } else {
        /* Placeholder border + music note */
        canvas_draw_frame(canvas, 0, 0, ART_WIDTH, ART_HEIGHT);
        draw_music_note(canvas, ART_WIDTH / 2 - 4, ART_HEIGHT / 2 - 10);
    }

    /* ── Separator ─── */
    canvas_draw_line(canvas, 0, SEP_Y, SCREEN_W - 1, SEP_Y);

    /* ── Status bar ─── */
    /* Play / pause icon */
    if(app->is_playing) {
        draw_play_icon(canvas, ICON_X, ICON_Y);
    } else {
        draw_pause_icon(canvas, ICON_X, ICON_Y);
    }

    /* Connection / hint text */
    canvas_set_font(canvas, FontSecondary);
    if(app->connected) {
        canvas_draw_str(canvas, STATUS_TXT_X, STATUS_Y, "OK  <  >  ^  v");
    } else {
        canvas_draw_str(canvas, STATUS_TXT_X, STATUS_Y, "Waiting BT...");
    }
}

/* ═══════════════════ Input callback ═══════════════════════════ */

static void input_callback(InputEvent* event, void* ctx) {
    FuriMessageQueue* queue = (FuriMessageQueue*)ctx;
    furi_message_queue_put(queue, event, FuriWaitForever);
}

/* ═══════════════════ Scroll / watchdog timer ══════════════════ */

static void tick_timer_callback(void* ctx) {
    RemoteMediaPlayerApp* app = (RemoteMediaPlayerApp*)ctx;

    /* Advance title scroll */
    int title_len = (int)strlen(app->title);
    if(title_len > DISPLAY_CHARS) {
        int max_offset = title_len - DISPLAY_CHARS;
        app->title_scroll_tick++;
        if(app->title_scroll_tick > max_offset + SCROLL_PAUSE_TICKS) {
            app->title_scroll_tick = 0;
        }
    } else {
        app->title_scroll_tick = 0;
    }

    /* Advance artist scroll */
    int artist_len = (int)strlen(app->artist);
    if(artist_len > DISPLAY_CHARS) {
        int max_offset = artist_len - DISPLAY_CHARS;
        app->artist_scroll_tick++;
        if(app->artist_scroll_tick > max_offset + SCROLL_PAUSE_TICKS) {
            app->artist_scroll_tick = 0;
        }
    } else {
        app->artist_scroll_tick = 0;
    }

    /* Connection watchdog */
    uint32_t now = furi_hal_rtc_get_timestamp();
    if(app->connected && (now - app->last_rx_ts > CONN_TIMEOUT_S)) {
        app->connected = false;
    }

    view_port_update(app->view_port);
}

/* ═══════════════════ App lifecycle ════════════════════════════ */

static RemoteMediaPlayerApp* app_alloc(void) {
    RemoteMediaPlayerApp* app = malloc(sizeof(RemoteMediaPlayerApp));
    memset(app, 0, sizeof(RemoteMediaPlayerApp));

    strncpy(app->title,  "Not playing", TITLE_MAX_LEN  - 1);
    strncpy(app->artist, "No artist",   ARTIST_MAX_LEN - 1);

    app->event_queue = furi_message_queue_alloc(8, sizeof(InputEvent));
    app->view_port   = view_port_alloc();
    app->notification = furi_record_open(RECORD_NOTIFICATION);
    app->gui          = furi_record_open(RECORD_GUI);
    app->bt           = furi_record_open(RECORD_BT);

    view_port_draw_callback_set(app->view_port, render_callback, app);
    view_port_input_callback_set(app->view_port, input_callback, app->event_queue);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);

    /* Scroll/watchdog timer fires every 300 ms */
    app->tick_timer = furi_timer_alloc(tick_timer_callback, FuriTimerTypePeriodic, app);

    return app;
}

static void app_free(RemoteMediaPlayerApp* app) {
    furi_timer_free(app->tick_timer);
    gui_remove_view_port(app->gui, app->view_port);
    view_port_free(app->view_port);
    furi_message_queue_free(app->event_queue);
    furi_record_close(RECORD_NOTIFICATION);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_BT);
    free(app);
}

/* ═══════════════════ Entry point ══════════════════════════════ */

int32_t remote_media_player_app(void* p) {
    UNUSED(p);

    RemoteMediaPlayerApp* app = app_alloc();

    /* ── BLE setup (same pattern as pc_monitor) ── */
    bt_disconnect(app->bt);
    furi_delay_ms(200); /* Let 2nd core flush NVM */

    bt_keys_storage_set_storage_path(app->bt, "/ext/apps_data/remote_media_player/.rmp_bt.keys");

    BleProfileSerialParams ble_params = {
        .device_name_prefix = "FMedia",
        .mac_xor            = 0x0007,
    };
    app->ble_serial_profile =
        bt_profile_start(app->bt, ble_profile_serial, &ble_params);

    furi_check(app->ble_serial_profile);

    ble_profile_serial_set_event_callback(
        app->ble_serial_profile, BT_BUFFER_SIZE, ble_rx_callback, app);

    furi_hal_bt_start_advertising();

    furi_timer_start(app->tick_timer, 300);

    /* ── Main event loop ── */
    InputEvent event;
    bool running = true;
    while(running) {
        if(furi_message_queue_get(app->event_queue, &event, 100) != FuriStatusOk) {
            continue;
        }
        if(event.type != InputTypeShort && event.type != InputTypeRepeat) continue;

        switch(event.key) {
        case InputKeyBack:
            running = false;
            break;
        case InputKeyOk:
            send_cmd(app, "C:PP\n");
            break;
        case InputKeyRight:
            send_cmd(app, "C:NX\n");
            break;
        case InputKeyLeft:
            send_cmd(app, "C:PV\n");
            break;
        case InputKeyUp:
            send_cmd(app, "C:VU\n");
            break;
        case InputKeyDown:
            send_cmd(app, "C:VD\n");
            break;
        default:
            break;
        }
    }

    /* ── Teardown ── */
    furi_timer_stop(app->tick_timer);

    ble_profile_serial_set_event_callback(app->ble_serial_profile, 0, NULL, NULL);
    bt_disconnect(app->bt);
    furi_delay_ms(200);
    bt_keys_storage_set_default_path(app->bt);
    bt_profile_restore_default(app->bt);

    app_free(app);
    return 0;
}
