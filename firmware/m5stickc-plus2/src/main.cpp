// Claude Desktop "Hardware Buddy" firmware for M5StickC Plus2.
//
// Wire protocol reverse-engineered from app.asar; see docs/BLE-PROTOCOL.md.
// Two transports supported, selected at build time via platformio.ini envs:
//
//   TRANSPORT_BLE  — Nordic UART Service over Bluetooth LE. Advertises as
//                    "Nibblet", pairs with the real Claude Desktop app.
//   TRANSPORT_USB  — USB CDC serial at 115200 8N1. Use with test/host.mjs
//                    when no BT dongle is on the PC.
//
// Message handling, display, buttons, persistence, and the permission flow
// are identical between the two — only the byte-pipe under send_line() /
// transport_pump() changes.

#include <M5Unified.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <mbedtls/base64.h>
#include <sys/time.h>

#if defined(TRANSPORT_BLE)
  #include <NimBLEDevice.h>
  #include "freertos/FreeRTOS.h"
  #include "freertos/stream_buffer.h"
#elif !defined(TRANSPORT_USB)
  #error "Define TRANSPORT_BLE or TRANSPORT_USB in build_flags"
#endif

// -----------------------------------------------------------------------------
// Config
// -----------------------------------------------------------------------------
static const char*    FW_VERSION           = "0.6.1";
static const size_t   MAX_LINE             = 4096;    // turn events can be ~4 KB
static const uint32_t CONNECTED_WINDOW_MS  = 30000;   // 3× the 10 s idle push

// Power management: screen stays bright while anything interesting happens,
// then dims, then fully switches off the backlight. Any button press or any
// incoming "wake-worthy" event (new prompt, turn event, connect, time sync)
// brings it back. Idle heartbeat state pushes do NOT count as wake events —
// otherwise the screen would never actually sleep.
static const uint32_t DIM_AFTER_MS   = 30000;         // 30 s -> dim
static const uint32_t OFF_AFTER_MS   = 120000;        // 2 min -> backlight off
static const uint8_t  BRIGHTNESS_FULL = 200;
static const uint8_t  BRIGHTNESS_DIM  = 40;
static const uint32_t LOOP_DELAY_MS  = 25;            // 40 Hz main loop

// Reaction / animation timings
static const uint32_t REACT_MS           = 800;
static const uint32_t LEVEL_UP_MS        = 1500;
static const uint32_t TURN_BUBBLE_MS     = 3000;
static const uint32_t DOUBLE_TAP_WIN_MS  = 400;
static const int      LOW_BATT_PCT       = 15;

#if defined(TRANSPORT_BLE)
static const char* NUS_SERVICE = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";
static const char* NUS_RX      = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";
static const char* NUS_TX      = "6e400003-b5a3-f393-e0a9-e50e24dcca9e";
// Advertising name MUST start with "nibblet" or "claude" (case-insensitive)
// to pass the app's main-process filter. See BLE-PROTOCOL.md §1.1.
static const char* BLE_NAME    = "Nibblet";
#endif

// -----------------------------------------------------------------------------
// Runtime state (transport-independent)
// -----------------------------------------------------------------------------
static String line_buf;
static Preferences prefs;

static uint32_t last_rx_ms = 0;
static int32_t  tz_offset_s = 0;
static bool     time_synced = false;

static String owner_name;                  // ≤20 chars
static String device_name;                 // ≤20 chars, default "Nibblet"

// Gameified counters — persisted to NVS, updated on events.
struct Counters {
    uint32_t approved   = 0;   // permission=once button presses over lifetime
    uint32_t denied     = 0;   // permission=deny button presses
    uint32_t napped_ms  = 0;   // cumulative ms with backlight at 0
    uint32_t petted     = 0;   // double-tap-A affection counter
    uint32_t last_save  = 0;   // millis() of last NVS write
};
static Counters ctr;

// Derived, refreshed each draw — smooth out the bars rather than jumping.
struct Pet {
    int     mood   = 5;        // 0..5 hearts
    int     fed    = 3;        // 0..5 hearts
    int     energy = 6;        // 0..8 bars
    int     level  = 1;        // 1+
};
static Pet pet;
static uint32_t last_nap_tick_ms = 0;

// Animation / reaction state
enum ReactKind { REACT_NONE, REACT_APPROVE, REACT_DENY, REACT_PET };
static ReactKind react_kind = REACT_NONE;
static uint32_t  react_start_ms = 0;
static uint32_t  level_up_start_ms = 0;
static int       last_seen_level  = 1;
static uint32_t  turn_bubble_start_ms = 0;
static String    turn_bubble_text;
static uint32_t  btn_a_last_release_ms = 0;

struct StateView {
    String   msg;
    int      total = 0;
    int      running = 0;
    int      waiting = 0;
    uint32_t tokens = 0;
    uint32_t tokens_today = 0;
    String   last_entry;
};
static StateView view;

struct Prompt {
    String id;
    String tool;
    String hint;
    bool   dirty = false;
};
static Prompt prompt;

struct PackUpload {
    bool     active = false;
    String   pack_name;
    uint32_t pack_total = 0;
    String   file_name;
    uint32_t file_expected = 0;
    uint32_t file_received = 0;
    uint32_t chunks_seen  = 0;
};
static PackUpload up;

static String last_turn_role;
static String last_turn_preview;

static bool     display_dirty = true;   // full-screen redraw needed
static bool     pet_dirty     = false;  // only the pet-area sprite needs pushing
static uint32_t last_wake_ms  = 0;      // any user/event activity
static uint8_t  cur_brightness = BRIGHTNESS_FULL;

// Off-screen sprite for the pet + name + turn-bubble area. Drawing into a
// RAM-backed sprite and pushing it in one SPI blit eliminates the flicker
// that comes from clearing+redrawing the pet area on every animation frame.
static LGFX_Sprite pet_spr(&M5.Display);
static const int PET_SPR_Y = 14;
static const int PET_SPR_H = 82;        // y=14..96, stat rows start at 96

// -----------------------------------------------------------------------------
// Tiny helpers
// -----------------------------------------------------------------------------
static String str_clip(const String& s, int n) {
    return s.length() > (unsigned)n ? s.substring(0, n) : s;
}

// -----------------------------------------------------------------------------
// Power / display timeout
// -----------------------------------------------------------------------------
// Forward decl: defined in the persistence section below.
static void maybe_save_counters();

static void wake_display() {
    last_wake_ms = millis();
    // Actual brightness change happens in update_display_power() on the main
    // task, so this is safe to call from a BLE callback.
    if (cur_brightness != BRIGHTNESS_FULL) {
        display_dirty = true;
    }
}

static void update_display_power() {
    uint32_t now = millis();
    uint32_t idle = now - last_wake_ms;
    uint8_t want;
    if      (idle > OFF_AFTER_MS) want = 0;
    else if (idle > DIM_AFTER_MS) want = BRIGHTNESS_DIM;
    else                          want = BRIGHTNESS_FULL;

    // Accumulate "nap" time while the backlight is fully off.
    uint32_t dt = now - last_nap_tick_ms;
    last_nap_tick_ms = now;
    if (cur_brightness == 0 && dt < 5000) {    // ignore big jumps (e.g. boot)
        ctr.napped_ms += dt;
        maybe_save_counters();
    }

    if (want != cur_brightness) {
        cur_brightness = want;
        M5.Display.setBrightness(cur_brightness);
    }
}

static void dbg(const String& m) {
#if defined(TRANSPORT_BLE)
    // In BLE mode Serial is not the protocol channel, so it's safe as a
    // debug log. In USB mode any non-JSON output would confuse the host, so
    // we drop it.
    Serial.println(m);
#endif
}

// -----------------------------------------------------------------------------
// Transport interface (write + pump + connected)
// -----------------------------------------------------------------------------
static void transport_write(const char* data, size_t len);
static void transport_pump();
static bool transport_connected();

#if defined(TRANSPORT_BLE)

// NimBLE bits.
// The write callback runs on the NimBLE host task, so we push bytes through
// a FreeRTOS StreamBuffer and drain it from the main loop. That way heavy
// work (JSON parse, display redraw, notify-back) happens on the main task
// where we control timing.
static NimBLECharacteristic* g_tx_char = nullptr;
static volatile bool     g_ble_connected = false;
static volatile uint16_t g_ble_mtu       = 23;
static StreamBufferHandle_t g_rx_stream  = nullptr;

class RxCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* c) override {
        std::string v = c->getValue();
        if (!v.empty() && g_rx_stream) {
            xStreamBufferSend(g_rx_stream, v.data(), v.size(), 0);
        }
    }
};

class SrvCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer*) override {
        g_ble_connected = true;
        last_rx_ms = millis();
        wake_display();
    }
    void onConnect(NimBLEServer*, ble_gap_conn_desc*) override {
        g_ble_connected = true;
        last_rx_ms = millis();
        wake_display();
    }
    void onDisconnect(NimBLEServer*) override {
        g_ble_connected = false;
        g_ble_mtu = 23;
        wake_display();
        // clear any in-flight upload state — a disconnect mid-upload means
        // the next pair would desync otherwise.
        up.active = false;
        // keep advertising for the next client
        NimBLEDevice::startAdvertising();
    }
    void onMTUChange(uint16_t MTU, ble_gap_conn_desc*) override {
        g_ble_mtu = MTU;
    }
};

static void transport_begin() {
    g_rx_stream = xStreamBufferCreate(8192, 1);

    NimBLEDevice::init(BLE_NAME);
    NimBLEDevice::setMTU(256);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);

    NimBLEServer* server = NimBLEDevice::createServer();
    server->setCallbacks(new SrvCallbacks());

    NimBLEService* service = server->createService(NUS_SERVICE);

    NimBLECharacteristic* rx = service->createCharacteristic(
        NUS_RX,
        NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR
    );
    rx->setCallbacks(new RxCallbacks());

    g_tx_char = service->createCharacteristic(
        NUS_TX,
        NIMBLE_PROPERTY::NOTIFY
    );

    service->start();

    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    adv->addServiceUUID(NUS_SERVICE);
    adv->setScanResponse(true);
    // advertising name comes from NimBLEDevice::init(BLE_NAME)
    adv->start();

    // Keep USB Serial running at 115200 so `pio device monitor` shows debug
    // lines while we're on BLE.
    Serial.begin(115200);
    dbg(String("[ble] advertising as '") + BLE_NAME + "' — service " + NUS_SERVICE);
}

static void transport_write(const char* data, size_t len) {
    if (!g_tx_char || !g_ble_connected) return;
    size_t chunk = g_ble_mtu > 3 ? (size_t)g_ble_mtu - 3 : 20;
    if (chunk > 240) chunk = 240;      // defensive cap
    // Fast path: most acks and short messages fit in one notification.
    if (len <= chunk) {
        g_tx_char->setValue((const uint8_t*)data, len);
        g_tx_char->notify();
        return;
    }
    // Fragmented path (big state push at low MTU, turn events, pack acks).
    // Yield between fragments so the NimBLE host task can drain its queue;
    // without this we can silently drop notifications when the stack is full.
    for (size_t i = 0; i < len; i += chunk) {
        size_t n = (len - i < chunk) ? (len - i) : chunk;
        g_tx_char->setValue((const uint8_t*)(data + i), n);
        g_tx_char->notify();
        if (i + chunk < len) vTaskDelay(1 / portTICK_PERIOD_MS);
    }
}

// forward decl; defined after handle_line()
static void handle_line(const String& line);

static void transport_pump() {
    if (!g_rx_stream) return;
    uint8_t buf[256];
    while (true) {
        size_t n = xStreamBufferReceive(g_rx_stream, buf, sizeof(buf), 0);
        if (n == 0) break;
        for (size_t i = 0; i < n; i++) {
            char c = (char)buf[i];
            if (c == '\r') continue;
            if (c == '\n') {
                if (line_buf.length() > 0) {
                    handle_line(line_buf);
                    line_buf = "";
                }
                continue;
            }
            if (line_buf.length() < MAX_LINE) line_buf += c;
            else line_buf = "";
        }
    }
}

static bool transport_connected() {
    return g_ble_connected;
}

#else  // TRANSPORT_USB --------------------------------------------------------

static void transport_begin() {
    Serial.setRxBufferSize(8192);
    Serial.begin(115200);
}

static void transport_write(const char* data, size_t len) {
    Serial.write((const uint8_t*)data, len);
}

static void handle_line(const String& line);

static void transport_pump() {
    while (Serial.available() > 0) {
        char c = (char)Serial.read();
        if (c == '\r') continue;
        if (c == '\n') {
            if (line_buf.length() > 0) {
                handle_line(line_buf);
                line_buf = "";
            }
            continue;
        }
        if (line_buf.length() < MAX_LINE) line_buf += c;
        else line_buf = "";
    }
}

static bool transport_connected() {
    return last_rx_ms > 0 && (millis() - last_rx_ms) < CONNECTED_WINDOW_MS;
}

#endif // TRANSPORT_*

// -----------------------------------------------------------------------------
// Line output (used by every send_*)
// -----------------------------------------------------------------------------
static void send_line(const String& line) {
    transport_write(line.c_str(), line.length());
    static const char nl = '\n';
    transport_write(&nl, 1);
}

static void write_doc(JsonDocument& doc) {
    String out;
    serializeJson(doc, out);
    send_line(out);
}

static void send_ack(const char* key, bool ok) {
    JsonDocument d;
    d["ack"] = key;
    d["ok"]  = ok;
    write_doc(d);
}

static void send_ack_err(const char* key, const char* err) {
    JsonDocument d;
    d["ack"]   = key;
    d["ok"]    = false;
    d["error"] = err;
    write_doc(d);
}

static void send_ack_n(const char* key, bool ok, uint32_t n) {
    JsonDocument d;
    d["ack"] = key;
    d["ok"]  = ok;
    d["n"]   = n;
    write_doc(d);
}

static void send_status_ack() {
    JsonDocument d;
    d["ack"]  = "status";
    d["ok"]   = true;
    JsonObject data = d["data"].to<JsonObject>();
    data["fw"]          = FW_VERSION;
    data["uptime_s"]    = (uint32_t)(millis() / 1000);
    int batt = M5.Power.getBatteryLevel();
    if (batt >= 0) data["battery_pct"] = batt;
    data["charging"]    = M5.Power.isCharging();
    data["free_heap"]   = (uint32_t)ESP.getFreeHeap();
    data["owner"]       = owner_name;
    data["device_name"] = device_name;
    data["tz_offset_s"] = tz_offset_s;
    data["time_synced"] = time_synced;
#if defined(TRANSPORT_BLE)
    data["transport"]   = "ble";
    data["mtu"]         = g_ble_mtu;
#else
    data["transport"]   = "usb";
#endif
    write_doc(d);
}

static void send_permission(const String& id, const char* decision) {
    JsonDocument d;
    d["cmd"]      = "permission";
    d["id"]       = id;
    d["decision"] = decision;
    write_doc(d);
}

// -----------------------------------------------------------------------------
// Persistence
// -----------------------------------------------------------------------------
static void load_nvs() {
    prefs.begin("buddy", true);
    owner_name  = prefs.getString("owner", "");
    device_name = prefs.getString("dname", "Nibblet");
    prefs.end();
}

static void save_owner() {
    prefs.begin("buddy", false);
    prefs.putString("owner", owner_name);
    prefs.end();
}

static void save_dname() {
    prefs.begin("buddy", false);
    prefs.putString("dname", device_name);
    prefs.end();
}

static void load_counters() {
    prefs.begin("buddy", true);
    ctr.approved  = prefs.getUInt("c_ok",   0);
    ctr.denied    = prefs.getUInt("c_no",   0);
    ctr.napped_ms = prefs.getUInt("c_nap",  0);
    ctr.petted    = prefs.getUInt("c_pet",  0);
    prefs.end();
    // Initialize "seen" level so the splash doesn't fire retroactively on boot.
    last_seen_level = 1 + (ctr.approved + ctr.denied) / 25;
}

static void save_counters() {
    prefs.begin("buddy", false);
    prefs.putUInt("c_ok",  ctr.approved);
    prefs.putUInt("c_no",  ctr.denied);
    prefs.putUInt("c_nap", ctr.napped_ms);
    prefs.putUInt("c_pet", ctr.petted);
    prefs.end();
    ctr.last_save = millis();
}

static void maybe_save_counters() {
    // Save at most once a minute to spare NVS write cycles (~100k).
    if (millis() - ctr.last_save > 60000UL) save_counters();
}

// -----------------------------------------------------------------------------
// Command handlers
// -----------------------------------------------------------------------------
static void handle_time(JsonVariantConst v) {
    if (!v.is<JsonArrayConst>()) return;
    JsonArrayConst arr = v.as<JsonArrayConst>();
    if (arr.size() < 2) return;
    uint32_t epoch = arr[0].as<uint32_t>();
    tz_offset_s    = arr[1].as<int32_t>();
    struct timeval tv = { .tv_sec = (time_t)epoch, .tv_usec = 0 };
    settimeofday(&tv, nullptr);
    time_synced = true;
    wake_display();      // first message of a fresh connect
}

static void handle_owner(JsonDocument& msg) {
    const char* n = msg["name"] | "";
    String v(n);
    if (v.length() > 20) v = v.substring(0, 20);
    owner_name = v;
    save_owner();
    display_dirty = true;
    send_ack("owner", true);
}

static void handle_name(JsonDocument& msg) {
    const char* n = msg["name"] | "";
    String v(n);
    if (v.length() > 20) v = v.substring(0, 20);
    if (v.length() == 0) v = "Nibblet";
    device_name = v;
    save_dname();
    display_dirty = true;
    send_ack("name", true);
}

static void handle_status_request() {
    send_status_ack();
}

static void handle_char_begin(JsonDocument& msg) {
    up.active        = true;
    up.pack_name     = (const char*)(msg["name"]  | "");
    up.pack_total    = msg["total"] | 0U;
    up.file_name     = "";
    up.file_expected = 0;
    up.file_received = 0;
    up.chunks_seen   = 0;
    display_dirty    = true;
    send_ack("char_begin", true);
}

static void handle_file(JsonDocument& msg) {
    if (!up.active) { send_ack_err("file", "no active upload"); return; }
    up.file_name     = (const char*)(msg["path"] | "");
    up.file_expected = msg["size"] | 0U;
    up.file_received = 0;
    display_dirty    = true;
    send_ack("file", true);
}

static void handle_chunk(JsonDocument& msg) {
    if (!up.active || up.file_name.length() == 0) {
        send_ack_err("chunk", "no active file");
        return;
    }
    const char* b64 = msg["d"] | "";
    size_t b64_len  = strlen(b64);
    if (b64_len == 0) { send_ack_err("chunk", "empty d"); return; }

    static uint8_t decode_buf[512];
    size_t decoded = 0;
    int rc = mbedtls_base64_decode(decode_buf, sizeof(decode_buf), &decoded,
                                   (const uint8_t*)b64, b64_len);
    if (rc != 0) { send_ack_err("chunk", "bad base64"); return; }

    up.file_received += decoded;
    up.chunks_seen++;
    // Bytes discarded — see BLE-PROTOCOL.md §3.7. To actually persist the
    // pack, stream decode_buf into LittleFS here.
    send_ack("chunk", true);
    if ((up.chunks_seen & 7) == 0) display_dirty = true;
}

static void handle_file_end() {
    if (!up.active) { send_ack_err("file_end", "no active upload"); return; }
    // PC checks ack.n == the size it gave us in {cmd:"file"}. Report truth.
    send_ack_n("file_end", true, up.file_received);
    up.file_name = "";
    up.file_expected = 0;
    up.file_received = 0;
    display_dirty = true;
}

static void handle_char_end() {
    if (!up.active) { send_ack_err("char_end", "no active upload"); return; }
    up.active = false;
    display_dirty = true;
    send_ack("char_end", true);
}

static void handle_state_push(JsonDocument& msg) {
    view.msg          = (const char*)(msg["msg"]          | "");
    view.total        = msg["total"]        | 0;
    view.running      = msg["running"]      | 0;
    view.waiting      = msg["waiting"]      | 0;
    view.tokens       = msg["tokens"]       | 0U;
    view.tokens_today = msg["tokens_today"] | 0U;

    view.last_entry = "";
    JsonVariantConst e = msg["entries"];
    if (e.is<JsonArrayConst>()) {
        JsonArrayConst arr = e.as<JsonArrayConst>();
        if (arr.size() > 0) {
            JsonVariantConst v = arr[arr.size() - 1];
            if (v.is<const char*>()) view.last_entry = v.as<const char*>();
        }
    }

    bool prompt_changed = false;
    JsonVariantConst p = msg["prompt"];
    if (p.is<JsonObjectConst>()) {
        JsonObjectConst po = p.as<JsonObjectConst>();
        String new_id   = (const char*)(po["id"]   | "");
        String new_tool = (const char*)(po["tool"] | "");
        String new_hint = (const char*)(po["hint"] | "");
        if (new_id != prompt.id || new_tool != prompt.tool ||
            new_hint != prompt.hint) {
            prompt.id = new_id;
            prompt.tool = new_tool;
            prompt.hint = new_hint;
            prompt.dirty = true;
            prompt_changed = true;
        }
    } else if (prompt.id.length() > 0) {
        prompt.id = "";
        prompt.tool = "";
        prompt.hint = "";
        prompt.dirty = true;
        prompt_changed = true;
    }
    display_dirty = true;
    // Wake the screen only on interesting state: a permission prompt just
    // arrived/cleared, or Claude is actively working. Idle heartbeats
    // should NOT wake us — that would defeat the dim-off timer.
    if (prompt_changed || view.running > 0 || view.waiting > 0) {
        wake_display();
    }
}

static void handle_turn_event(JsonDocument& msg) {
    last_turn_role = (const char*)(msg["role"] | "");
    JsonVariantConst c = msg["content"];
    String preview;
    if (c.is<const char*>()) {
        preview = c.as<const char*>();
    } else if (c.is<JsonArrayConst>()) {
        for (JsonVariantConst block : c.as<JsonArrayConst>()) {
            const char* t = block["type"] | "";
            if (!strcmp(t, "text")) {
                preview = (const char*)(block["text"] | "");
                break;
            } else if (!strcmp(t, "tool_use")) {
                preview = String("(tool ") + (const char*)(block["name"] | "?") + ")";
                break;
            }
        }
    }
    if (preview.length() > 60) preview = preview.substring(0, 60) + "...";
    last_turn_preview = preview;
    // Short preview for the bubble next to the pet — ≤16 chars reads at 1x.
    turn_bubble_text = preview.length() > 0
                        ? (preview.length() > 16 ? preview.substring(0, 16) + "…" : preview)
                        : String("...");
    turn_bubble_start_ms = millis();
    display_dirty = true;
    wake_display();
}

static void handle_line(const String& line) {
    String trimmed = line;
    trimmed.trim();
    if (trimmed.length() == 0 || trimmed[0] != '{') return;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, trimmed);
    if (err) return;

    last_rx_ms = millis();

    JsonVariantConst timev = doc["time"];
    if (timev.is<JsonArrayConst>()) { handle_time(timev); return; }

    const char* cmd = doc["cmd"] | (const char*)nullptr;
    if (cmd) {
        if      (!strcmp(cmd, "owner"))      handle_owner(doc);
        else if (!strcmp(cmd, "name"))       handle_name(doc);
        else if (!strcmp(cmd, "status"))     handle_status_request();
        else if (!strcmp(cmd, "char_begin")) handle_char_begin(doc);
        else if (!strcmp(cmd, "file"))       handle_file(doc);
        else if (!strcmp(cmd, "chunk"))      handle_chunk(doc);
        else if (!strcmp(cmd, "file_end"))   handle_file_end();
        else if (!strcmp(cmd, "char_end"))   handle_char_end();
        return;
    }

    const char* evt = doc["evt"] | (const char*)nullptr;
    if (evt) {
        if (!strcmp(evt, "turn")) handle_turn_event(doc);
        return;
    }

    if (!doc["msg"].isNull() || !doc["total"].isNull()) {
        handle_state_push(doc);
    }
}

// -----------------------------------------------------------------------------
// Buttons (only meaningful during an active permission prompt)
// -----------------------------------------------------------------------------
static void trigger_reaction(ReactKind k) {
    react_kind = k;
    react_start_ms = millis();
    display_dirty = true;
}

static void pump_buttons() {
    bool a = M5.BtnA.wasReleased();
    bool b = M5.BtnB.wasReleased();
    if (!a && !b) return;

    // Phone-style wake: first press while dim/off only wakes the display.
    bool was_asleep = (cur_brightness < BRIGHTNESS_FULL);
    wake_display();
    if (was_asleep) return;

    // No active permission prompt → only BtnA has a meaning (double-tap = pet).
    if (prompt.id.length() == 0) {
        if (a) {
            uint32_t now = millis();
            if (now - btn_a_last_release_ms < DOUBLE_TAP_WIN_MS) {
                ctr.petted++;
                trigger_reaction(REACT_PET);
                maybe_save_counters();
            }
            btn_a_last_release_ms = now;
        }
        display_dirty = true;
        return;
    }

    // Active prompt: A=approve-once, B=deny.
    const char* decision = a ? "once" : "deny";
    send_permission(prompt.id, decision);
    if (a) {
        ctr.approved++;
        trigger_reaction(REACT_APPROVE);
    } else {
        ctr.denied++;
        trigger_reaction(REACT_DENY);
    }
    maybe_save_counters();
    prompt.id = "";
    prompt.tool = "";
    prompt.hint = "";
    prompt.dirty = true;
    display_dirty = true;
    // reset the double-tap window so "approve then pet" doesn't instantly
    // trigger via the same press.
    btn_a_last_release_ms = 0;
}

// -----------------------------------------------------------------------------
// Display — Tamagotchi-style portrait layout (135x240)
// -----------------------------------------------------------------------------
// Layout map (top to bottom):
//   [0..14]     top bar       : link indicator + battery %
//   [14..94]    pet area      : creature sprite + name
//   [94..150]   stat bars     : mood / fed / energy with level
//   [150..236]  counter list  : approved / denied / napped / tokens / today
// Permission prompt takes over the stat/counter area (14..236) with a red
// panel and big APPROVE? banner.

// palette
static const uint16_t COL_BG        = 0x0000;
static const uint16_t COL_TEXT      = 0xFFFF;
static const uint16_t COL_DIM       = 0x4A69;   // mid grey
static const uint16_t COL_HEART     = 0xF800;   // red
static const uint16_t COL_EMPTY     = 0x2104;   // very dark grey
static const uint16_t COL_BAR_FED   = 0xFCE0;   // orange
static const uint16_t COL_BAR_ENERGY= 0x07E0;   // green
static const uint16_t COL_PET_BODY  = 0x3666;   // muted olive
static const uint16_t COL_PET_BELLY = 0x8E2D;   // lighter green
static const uint16_t COL_PET_DARK  = 0x1243;
static const uint16_t COL_PANEL_ALRT= 0x6000;   // dark red panel

// -------- formatting helpers --------

static String format_big(uint32_t n) {
    if (n < 1000) return String(n);
    char buf[16];
    if (n < 1000000UL) {
        snprintf(buf, sizeof(buf), "%.1fK", n / 1000.0f);
    } else {
        snprintf(buf, sizeof(buf), "%.1fM", n / 1000000.0f);
    }
    return String(buf);
}

static String format_nap(uint32_t ms) {
    uint32_t mins = ms / 60000UL;
    char buf[16];
    if (mins < 60) {
        snprintf(buf, sizeof(buf), "%lum", (unsigned long)mins);
    } else {
        uint32_t h = mins / 60;
        uint32_t m = mins % 60;
        snprintf(buf, sizeof(buf), "%luh%02lum",
                 (unsigned long)h, (unsigned long)m);
    }
    return String(buf);
}

// -------- stat computation --------

static void recompute_pet() {
    // mood: lifetime approval ratio maps to 0..5 hearts.
    int total = ctr.approved + ctr.denied;
    if (total == 0) pet.mood = 5;
    else {
        pet.mood = (int)((uint64_t)ctr.approved * 5 / total);
        if (ctr.denied > 0 && pet.mood > 4) pet.mood = 4;
    }

    // fed: tokens_today, 1 heart per 1000, up to 5
    pet.fed = (int)(view.tokens_today / 1000);
    if (pet.fed > 5) pet.fed = 5;

    // energy: battery % mapped to 0..8 cells
    int batt = M5.Power.getBatteryLevel();
    if (batt < 0) batt = 50;
    pet.energy = (batt * 8) / 100;
    if (pet.energy > 8) pet.energy = 8;
    if (pet.energy < 0) pet.energy = 0;

    // level: 1 per 25 lifetime decisions
    pet.level = 1 + (ctr.approved + ctr.denied) / 25;

    // Level up? Kick off splash; track current seen.
    if (pet.level > last_seen_level) {
        level_up_start_ms = millis();
        last_seen_level = pet.level;
    }
}

// -------- primitive drawers --------

static void draw_heart(int x, int y, bool filled) {
    auto& d = M5.Display;
    uint16_t c = filled ? COL_HEART : COL_EMPTY;
    // two circles + triangle, 8 px wide, 7 tall
    d.fillCircle(x + 2, y + 2, 2, c);
    d.fillCircle(x + 6, y + 2, 2, c);
    d.fillTriangle(x, y + 3, x + 8, y + 3, x + 4, y + 7, c);
}

static void draw_cell(int x, int y, bool filled, uint16_t col) {
    auto& d = M5.Display;
    d.fillRect(x, y, 7, 7, filled ? col : COL_EMPTY);
    d.drawRect(x, y, 7, 7, COL_DIM);
}

static void draw_stat_row(int y, const char* label, int filled, int total,
                         bool hearts, uint16_t bar_col) {
    auto& d = M5.Display;
    d.setTextSize(1);
    d.setTextColor(COL_TEXT, COL_BG);
    d.setCursor(4, y + 1);
    d.print(label);

    int cx = 38;
    for (int i = 0; i < total; i++) {
        if (hearts) draw_heart(cx + i * 10, y, i < filled);
        else        draw_cell (cx + i * 10, y, i < filled, bar_col);
    }
    // count on the right
    char buf[8];
    snprintf(buf, sizeof(buf), "%d/%d", filled, total);
    int bw = strlen(buf) * 6;
    d.setCursor(M5.Display.width() - bw - 4, y + 1);
    d.setTextColor(COL_DIM, COL_BG);
    d.print(buf);
}

// -------- pet sprite --------

// All three functions below draw into the off-screen pet_spr using LOCAL
// coordinates (y=0 of the sprite corresponds to y=PET_SPR_Y on the display).
// draw_pet_frame() below fills + pushes the sprite atomically.

static void sprite_draw_pet(int cx, int cy) {
    uint32_t now = millis();
    int batt_pct = M5.Power.getBatteryLevel();
    if (batt_pct < 0) batt_pct = 50;

    // Reaction animation offsets & overlay flags
    int dx = 0, dy = 0;
    float t = 0.0f;
    bool show_hearts = false, show_tear = false, show_hand = false;
    if (react_kind != REACT_NONE && now - react_start_ms < REACT_MS) {
        t = (now - react_start_ms) / (float)REACT_MS;
        switch (react_kind) {
            case REACT_APPROVE:
                dy = -(int)(10.0f * sinf(t * 3.14159f));
                show_hearts = true;
                break;
            case REACT_DENY:
                dx = (int)(5.0f * sinf(t * 15.7f));
                show_tear = true;
                break;
            case REACT_PET:
                dy = -(int)(2.0f * sinf(t * 12.5f));
                show_hand = true;
                break;
            default: break;
        }
    }
    int bx = cx + dx;
    int by = cy + dy;

    // Body
    pet_spr.fillEllipse(bx, by + 10, 22, 24, COL_PET_BODY);
    pet_spr.fillEllipse(bx, by + 16, 14, 14, COL_PET_BELLY);
    pet_spr.fillRect(bx - 10, by + 30, 7, 4, COL_PET_DARK);
    pet_spr.fillRect(bx + 3,  by + 30, 7, 4, COL_PET_DARK);
    // Eyes
    pet_spr.fillCircle(bx - 6, by, 3, COL_TEXT);
    pet_spr.fillCircle(bx + 6, by, 3, COL_TEXT);
    pet_spr.fillCircle(bx - 5, by + 1, 2, COL_PET_DARK);
    pet_spr.fillCircle(bx + 7, by + 1, 2, COL_PET_DARK);
    // Mouth — reaction > hungry > mood
    bool hungry = (batt_pct < LOW_BATT_PCT);
    if (react_kind == REACT_APPROVE) {
        pet_spr.drawLine(bx - 5, by + 8,  bx,     by + 11, COL_PET_DARK);
        pet_spr.drawLine(bx,     by + 11, bx + 5, by + 8,  COL_PET_DARK);
    } else if (react_kind == REACT_DENY) {
        pet_spr.drawLine(bx - 5, by + 11, bx,     by + 8,  COL_PET_DARK);
        pet_spr.drawLine(bx,     by + 8,  bx + 5, by + 11, COL_PET_DARK);
    } else if (hungry) {
        pet_spr.fillCircle(bx, by + 10, 3, COL_PET_DARK);
        pet_spr.fillCircle(bx, by + 10, 2, 0xF800);
    } else if (pet.mood >= 4) {
        pet_spr.drawLine(bx - 4, by + 8,  bx,     by + 10, COL_PET_DARK);
        pet_spr.drawLine(bx,     by + 10, bx + 4, by + 8,  COL_PET_DARK);
    } else if (pet.mood >= 2) {
        pet_spr.drawLine(bx - 3, by + 9, bx + 3, by + 9, COL_PET_DARK);
    } else {
        pet_spr.drawLine(bx - 4, by + 10, bx,     by + 8,  COL_PET_DARK);
        pet_spr.drawLine(bx,     by + 8,  bx + 4, by + 10, COL_PET_DARK);
    }

    // Overlays
    if (show_hearts) {
        for (int i = 0; i < 3; i++) {
            int hx = cx - 12 + i * 10 + (i & 1 ? 2 : 0);
            int hy = cy - 4 - (int)(t * 26);
            if (hy > 0) {
                pet_spr.fillCircle(hx + 2, hy + 2, 2, COL_HEART);
                pet_spr.fillCircle(hx + 6, hy + 2, 2, COL_HEART);
                pet_spr.fillTriangle(hx, hy + 3, hx + 8, hy + 3, hx + 4, hy + 7, COL_HEART);
            }
        }
    }
    if (show_tear) {
        int ty = cy + 3 + (int)(t * 18);
        pet_spr.fillCircle(bx - 6, ty, 2, 0x07FF);
    }
    if (show_hand) {
        int hy = cy - 12 - (int)(2.0f * sinf(t * 18.0f));
        pet_spr.fillRoundRect(cx - 4, hy, 8, 5, 2, 0xFD59);
    }

    // Low-battery banner / sleepy Z's
    if (hungry) {
        pet_spr.setTextSize(1);
        pet_spr.setTextColor(0xF800, COL_BG);
        pet_spr.setCursor(cx + 14, cy - 6);
        if ((now / 500) & 1) pet_spr.print("feed!");
    } else if (pet.energy <= 2) {
        pet_spr.setTextColor(COL_DIM, COL_BG);
        pet_spr.setTextSize(1);
        pet_spr.setCursor(cx + 14, cy - 6);   pet_spr.print("z");
        pet_spr.setCursor(cx + 18, cy - 14);  pet_spr.print("z");
    }
}

static void sprite_draw_pet_name(int local_y) {
    int w = pet_spr.width();
    String nm;
    if (owner_name.length() > 0) nm = owner_name + "'s " + device_name;
    else                         nm = device_name;
    if (nm.length() > 18) nm = nm.substring(0, 18);
    pet_spr.setTextSize(1);
    pet_spr.setTextColor(COL_TEXT, COL_BG);
    int tw = nm.length() * 6;
    pet_spr.setCursor((w - tw) / 2, local_y);
    pet_spr.print(nm);
}

static void sprite_draw_turn_bubble() {
    if (turn_bubble_start_ms == 0) return;
    uint32_t elapsed = millis() - turn_bubble_start_ms;
    if (elapsed > TURN_BUBBLE_MS) return;

    int w = pet_spr.width();
    int bw = 58;
    int bh = 20;
    int bx = w - bw - 2;
    int by = 20 - PET_SPR_Y;    // global y=20 → local y=6

    pet_spr.fillRoundRect(bx, by, bw, bh, 4, 0x2104);
    pet_spr.drawRoundRect(bx, by, bw, bh, 4, COL_DIM);
    pet_spr.fillTriangle(bx, by + 8, bx - 4, by + 11, bx, by + 14, 0x2104);

    pet_spr.setTextSize(1);
    uint16_t col = (TURN_BUBBLE_MS - elapsed < 500) ? COL_DIM : COL_TEXT;
    pet_spr.setTextColor(col, 0x2104);
    int chars = (bw - 4) / 6;
    String t = str_clip(turn_bubble_text, chars);
    pet_spr.setCursor(bx + 3, by + 7);
    pet_spr.print(t);
}

// Fills the pet sprite, draws pet + name + bubble into it, then blits the
// whole thing to the display in one SPI transaction. Flicker-free even at
// 40 Hz animation frame rate.
static void draw_pet_frame() {
    pet_spr.fillSprite(COL_BG);
    int local_cx = pet_spr.width() / 2;
    int local_cy = 40 - PET_SPR_Y;       // global y=40 → local y=26
    sprite_draw_pet(local_cx, local_cy);
    sprite_draw_pet_name(76 - PET_SPR_Y);// global y=76 → local y=62
    sprite_draw_turn_bubble();
    pet_spr.pushSprite(0, PET_SPR_Y);
}

// --- Level-up full-screen splash --------------------------------------------
static void draw_level_up_splash() {
    auto& d = M5.Display;
    int w = d.width(), h = d.height();
    uint32_t elapsed = millis() - level_up_start_ms;
    float t = elapsed / (float)LEVEL_UP_MS;

    d.fillRect(0, 0, w, h, COL_BG);

    // Big "LV N!" bounced in with a slight scale-up arc
    int ty = 80 + (int)(6.0f * sinf(t * 3.14159f));
    char buf[16];
    snprintf(buf, sizeof(buf), "Lv %d!", pet.level);
    d.setTextSize(4);
    d.setTextColor(0xFFE0, COL_BG);   // yellow
    int tw = strlen(buf) * 24;
    d.setCursor((w - tw) / 2, ty);
    d.print(buf);

    d.setTextSize(1);
    d.setTextColor(COL_TEXT, COL_BG);
    const char* sub = "your pet leveled up";
    int sw = strlen(sub) * 6;
    d.setCursor((w - sw) / 2, ty + 50);
    d.print(sub);

    // Confetti — pseudo-random but stable positions, moving down
    for (int i = 0; i < 24; i++) {
        int px = (i * 29 + 7) % w;
        int py = (int)((i * 53 + elapsed / 3) % (h + 10));
        uint16_t col = (i % 3 == 0) ? 0xF800
                     : (i % 3 == 1) ? 0x07E0
                                    : 0x001F;
        d.fillRect(px, py, 2, 3, col);
    }
}

// -------- top bar --------

static void draw_top_bar() {
    auto& d = M5.Display;
    int w = d.width();
    d.fillRect(0, 0, w, 14, COL_BG);

    bool conn = transport_connected();
    d.setTextSize(1);
    d.setTextColor(conn ? 0x07E0 : COL_DIM, COL_BG);
    d.setCursor(2, 3);
    d.print(conn ? "*" : "o");

    int batt = M5.Power.getBatteryLevel();
    char bb[8];
    snprintf(bb, sizeof(bb), "%3d%%", batt);
    d.setTextColor(COL_TEXT, COL_BG);
    d.setCursor(w - 28, 3);
    d.print(bb);
}

// -------- main status (pet view) --------

// (pet name now drawn inside pet_spr by sprite_draw_pet_name)

static void draw_level_tag() {
    auto& d = M5.Display;
    int w = d.width();
    char lb[12];
    snprintf(lb, sizeof(lb), "Lv %d", pet.level);
    int tw = strlen(lb) * 6 + 8;
    int x = w - tw - 4;
    int y = 138;
    d.drawRect(x, y, tw, 12, COL_DIM);
    d.setTextSize(1);
    d.setTextColor(COL_TEXT, COL_BG);
    d.setCursor(x + 4, y + 2);
    d.print(lb);
}

static void draw_counters() {
    auto& d = M5.Display;
    int w = d.width();
    int y = 156;
    auto row = [&](const char* label, const String& value) {
        d.setTextSize(1);
        d.setTextColor(COL_DIM, COL_BG);
        d.setCursor(4, y + 1);
        d.print(label);
        d.setTextColor(COL_TEXT, COL_BG);
        int vw = value.length() * 6;
        d.setCursor(w - vw - 4, y + 1);
        d.print(value);
        y += 13;
    };
    row("approved", String(ctr.approved));
    row("denied",   String(ctr.denied));
    row("napped",   format_nap(ctr.napped_ms));
    row("tokens",   format_big(view.tokens));
    row("today",    format_big(view.tokens_today));
    if (ctr.petted > 0) row("petted", String(ctr.petted));
}

static void draw_main_status() {
    auto& d = M5.Display;
    int w = d.width();
    recompute_pet();

    // clear everything below the top bar
    d.fillRect(0, 14, w, d.height() - 14, COL_BG);

    // upload overlay — pet hides, show progress
    if (up.active) {
        d.setTextSize(2);
        d.setTextColor(0xFCE0, COL_BG);
        d.setCursor(4, 40);
        d.print("UPLOAD");
        d.setTextSize(1);
        d.setTextColor(COL_TEXT, COL_BG);
        d.setCursor(4, 70);
        d.print(str_clip(up.file_name, 20));
        char buf[40];
        snprintf(buf, sizeof(buf), "%lu / %lu",
                 (unsigned long)up.file_received,
                 (unsigned long)up.file_expected);
        d.setCursor(4, 86);
        d.print(buf);
        int pct = up.file_expected
                  ? (int)((uint64_t)up.file_received * 100 / up.file_expected)
                  : 0;
        if (pct > 100) pct = 100;
        d.drawRect(4, 110, w - 8, 6, COL_DIM);
        d.fillRect(5, 111, (w - 10) * pct / 100, 4, 0x07E0);
        return;
    }

    // Pet area drawn via sprite — atomic blit, no flicker.
    draw_pet_frame();

    // Static parts (only redrawn on display_dirty, not during animations)
    draw_stat_row( 96, "mood", pet.mood,   5, true,  COL_HEART);
    draw_stat_row(110, "fed",  pet.fed,    5, true,  COL_BAR_FED);
    draw_stat_row(124, "ener", pet.energy, 8, false, COL_BAR_ENERGY);

    draw_level_tag();

    draw_counters();
}

// -------- permission prompt — friendly "pet asks" layout --------

// The pet's "asking" face: bigger whites, pupils flicked up, little O mouth.
// Paired with a thought bubble containing a "?" — it reads as curious, not
// alarming.
static void draw_asking_pet(int cx, int cy) {
    auto& d = M5.Display;
    // body (slightly smaller than the main sprite)
    d.fillEllipse(cx, cy + 8, 18, 20, COL_PET_BODY);
    d.fillEllipse(cx, cy + 12, 12, 12, COL_PET_BELLY);
    // feet peeking
    d.fillRect(cx - 8, cy + 26, 6, 3, COL_PET_DARK);
    d.fillRect(cx + 2, cy + 26, 6, 3, COL_PET_DARK);
    // wide eyes, pupils looking up — curious/asking
    d.fillCircle(cx - 5, cy - 1, 3, COL_TEXT);
    d.fillCircle(cx + 5, cy - 1, 3, COL_TEXT);
    d.fillCircle(cx - 5, cy - 3, 1, COL_PET_DARK);
    d.fillCircle(cx + 5, cy - 3, 1, COL_PET_DARK);
    // small round mouth
    d.drawCircle(cx, cy + 7, 1, COL_PET_DARK);

    // thought bubble next to the pet: two small circles + a big one with "?"
    int bx = cx + 14, by = cy - 8;
    d.fillCircle(bx - 4, by + 8, 2, COL_DIM);
    d.fillCircle(bx - 1, by + 4, 3, COL_DIM);
    d.fillCircle(bx + 4, by,     6, COL_DIM);
    d.setTextSize(1);
    d.setTextColor(COL_BG, COL_DIM);
    d.setCursor(bx + 2, by - 3);
    d.print("?");
}

static void draw_main_prompt() {
    auto& d = M5.Display;
    int w = d.width(), h = d.height();
    // keep background friendly — black with a cheerful accent panel for tool
    d.fillRect(0, 14, w, h - 14, COL_BG);

    // pet centered at top
    draw_asking_pet(w / 2, 32);

    // "(name) asks" tag, amber — caught-your-eye without being alarming
    String nm = device_name.length() > 0 ? device_name : "Nibblet";
    if (nm.length() > 8) nm = nm.substring(0, 8);
    String title = nm + " asks";
    d.setTextSize(1);
    d.setTextColor(0xFCE0, COL_BG);  // amber
    int tw = title.length() * 6;
    d.setCursor((w - tw) / 2, 70);
    d.print(title);

    // tool name in a rounded green-bordered box — like a speech bubble
    int box_y = 84;
    int box_h = 26;
    d.drawRoundRect(4, box_y, w - 8, box_h, 6, 0x07E0);
    d.setTextSize(2);
    d.setTextColor(0x07E0, COL_BG);
    String tool = str_clip(prompt.tool, (w - 16) / 12);
    int tool_pixels = tool.length() * 12;
    int tx = (w - tool_pixels) / 2;
    if (tx < 6) tx = 6;
    d.setCursor(tx, box_y + 6);
    d.print(tool);

    // hint in two wrapped lines below
    d.setTextSize(1);
    d.setTextColor(COL_TEXT, COL_BG);
    int per_line = (w - 12) / 6;
    d.setCursor(6, box_y + box_h + 8);
    d.print(str_clip(prompt.hint, per_line));
    if ((int)prompt.hint.length() > per_line) {
        d.setCursor(6, box_y + box_h + 20);
        d.print(str_clip(prompt.hint.substring(per_line), per_line));
    }

    // Two big, friendly button labels stacked at the bottom.
    // A = green pill with "ok!", B = muted red pill with "nope".
    int by = h - 46;
    d.fillRoundRect(6, by, w - 12, 18, 6, 0x0460);        // dark-green pill
    d.setTextSize(2);
    d.setTextColor(0xAFE5, 0x0460);                       // pale green text
    d.setCursor(12, by + 2);
    d.print("A  ok!");

    by += 22;
    d.fillRoundRect(6, by, w - 12, 18, 6, 0x4000);        // muted dark red
    d.setTextColor(0xFD34, 0x4000);                       // soft coral
    d.setCursor(12, by + 2);
    d.print("B  nope");
}

static bool anim_active() {
    uint32_t now = millis();
    if (react_kind != REACT_NONE && now - react_start_ms < REACT_MS) return true;
    if (level_up_start_ms > 0 && now - level_up_start_ms < LEVEL_UP_MS) return true;
    if (turn_bubble_start_ms > 0 && now - turn_bubble_start_ms < TURN_BUBBLE_MS) return true;
    return false;
}

// Called from loop(); expires animation timers and asks for the right kind
// of redraw — full when an animation starts/ends, pet-only while it plays.
static void tick_animations() {
    uint32_t now = millis();
    if (react_kind != REACT_NONE && now - react_start_ms >= REACT_MS) {
        react_kind = REACT_NONE;
        pet_dirty = true;          // one final clean frame
    }
    if (level_up_start_ms > 0 && now - level_up_start_ms >= LEVEL_UP_MS) {
        level_up_start_ms = 0;
        display_dirty = true;      // restore normal view
    }
    if (turn_bubble_start_ms > 0 && now - turn_bubble_start_ms >= TURN_BUBBLE_MS) {
        turn_bubble_start_ms = 0;
        pet_dirty = true;
    }
    // Active animations each tick → keep only the pet sprite refreshing.
    // Level-up is the exception: it hijacks the whole screen, so we use
    // display_dirty there.
    if (level_up_start_ms > 0 && now - level_up_start_ms < LEVEL_UP_MS) {
        display_dirty = true;
    } else if (anim_active()) {
        pet_dirty = true;
    }
}

static void draw_ui() {
    uint32_t now = millis();
    bool level_up_active = level_up_start_ms > 0 &&
                           now - level_up_start_ms < LEVEL_UP_MS;

    if (level_up_active) {
        if (display_dirty) {
            display_dirty = false;
            pet_dirty = false;
            draw_level_up_splash();
        }
        return;
    }

    if (display_dirty) {
        display_dirty = false;
        pet_dirty = false;
        draw_top_bar();
        if (prompt.id.length() > 0) draw_main_prompt();
        else                        draw_main_status();
        return;
    }

    // Only the pet area needs a refresh (animation frame).
    if (pet_dirty && prompt.id.length() == 0) {
        pet_dirty = false;
        draw_pet_frame();
    } else {
        pet_dirty = false;
    }
}

// -----------------------------------------------------------------------------
// setup / loop
// -----------------------------------------------------------------------------
// Stage-by-stage boot so if we hang, the last visible line tells us where.
static void boot_msg(const char* line) {
    M5.Display.println(line);
}

void setup() {
    auto cfg = M5.config();
    M5.begin(cfg);
    M5.Display.setRotation(0);    // portrait, USB-C at top
    M5.Display.setBrightness(BRIGHTNESS_FULL);
    M5.Display.fillScreen(BLACK);

    // Allocate the pet sprite buffer once — ~22 KB of DRAM.
    pet_spr.setColorDepth(16);
    pet_spr.setPsram(false);
    pet_spr.createSprite(M5.Display.width(), PET_SPR_H);
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(WHITE, BLACK);
    M5.Display.setCursor(4, 4);
    boot_msg("Nibblet");
    M5.Display.printf("fw %s\n", FW_VERSION);
#if defined(TRANSPORT_BLE)
    boot_msg("step: load nvs");
#else
    boot_msg("step: load nvs");
#endif

    load_nvs();
    load_counters();
    view.msg = "boot";
    last_wake_ms = millis();
    last_nap_tick_ms = millis();

    boot_msg("step: transport");
    transport_begin();

    boot_msg("step: ready");
    delay(300);
    M5.Display.fillScreen(BLACK);
    display_dirty = true;
}

void loop() {
    M5.update();
    transport_pump();
    pump_buttons();
    update_display_power();
    tick_animations();
    draw_ui();

    // Longer loop delay = more time in FreeRTOS idle = lower average current.
    // 25 ms polling still feels responsive for buttons (40 Hz).
    delay(LOOP_DELAY_MS);
}
