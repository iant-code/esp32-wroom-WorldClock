// =============================================================================
// Diagnostics implementation — see diag.h
//
// Three layers of persistence:
//   1. RTC_NOINIT "breadcrumb"  — last-known uptime/heap/time/restart-cause,
//      refreshed every second.  Survives panics, watchdogs and soft resets
//      (lost on power-off, but then the reset reason tells you that anyway).
//   2. RTC_NOINIT event ring    — recent log lines, same survival rules.
//   3. NVS boot history         — one record per boot (reset reason, the
//      breadcrumb from before the reset, and a core-dump crash summary).
//      Written once per boot, so flash wear is negligible.  Survives power-off.
//
// The ESP32 Arduino core already writes an ELF core dump to the "coredump"
// flash partition on any panic; we summarise it at boot and serve it raw.
// =============================================================================
#include "diag.h"
#include "build_stamp.h"
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_attr.h>
#include <esp_partition.h>
#include <esp_core_dump.h>
#include <stdarg.h>
#include <time.h>

// ── Tunables ─────────────────────────────────────────────────────────────────
static constexpr const char* MDNS_NAME        = "worldclock";
static constexpr int         HISTORY_LEN      = 20;     // boot records in NVS
static constexpr int         EVENT_LEN        = 40;     // RTC event ring size
static constexpr int         EVENT_MSG_LEN    = 56;
static constexpr uint32_t    HEAP_EVENT_MS    = 15UL * 60UL * 1000UL;
static constexpr uint32_t    MAGIC            = 0xC10CD1A6;

// ── RTC-retained structures ──────────────────────────────────────────────────
struct Breadcrumb {
    uint32_t magic;
    uint32_t uptimeS;
    uint32_t freeHeap;
    uint32_t minHeap;
    uint32_t maxAlloc;
    uint32_t epoch;          // last wall-clock UTC seen (0 = not synced)
    char     cause[24];      // set by diagRestart(); empty = unplanned reset
    uint32_t check;
};

struct Event {
    uint32_t epoch;
    uint32_t uptimeS;
    char     msg[EVENT_MSG_LEN];
};

struct EventRing {
    uint32_t magic;
    uint16_t head;           // next slot to write
    uint16_t count;
    Event    e[EVENT_LEN];
};

RTC_NOINIT_ATTR static Breadcrumb crumb;
RTC_NOINIT_ATTR static EventRing  events;

// ── NVS boot record ──────────────────────────────────────────────────────────
struct BootRecord {
    uint32_t bootNo;
    uint8_t  resetReason;
    bool     prevValid;       // breadcrumb fields below are meaningful
    uint32_t prevUptimeS;
    uint32_t prevFreeHeap;
    uint32_t prevMinHeap;
    uint32_t prevMaxAlloc;
    uint32_t prevEpoch;       // ≈ time of the reset
    char     cause[24];
    bool     hasCrash;
    char     crashTask[16];
    uint32_t crashPC;
    uint32_t excCause;
    uint32_t excVaddr;
    uint8_t  btDepth;
    bool     btCorrupt;
    uint32_t bt[16];
};

static WebServer   server(80);
static bool        serverUp   = false;
static uint32_t    bootNo     = 0;
static BootRecord  thisBoot;
static uint32_t    lastCrumbMs = 0;
static uint32_t    lastHeapEvt = 0;

// =============================================================================
// Helpers
// =============================================================================
static uint32_t crumbCheck(const Breadcrumb& b)
{
    // FNV-1a over everything except the check field itself.
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&b);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < offsetof(Breadcrumb, check); i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

static bool crumbValid()
{
    return crumb.magic == MAGIC && crumb.check == crumbCheck(crumb);
}

static uint32_t nowEpoch()
{
    time_t t = time(nullptr);
    return (t > 1700000000) ? (uint32_t)t : 0;   // ignore pre-NTP 1970 times
}

static void fmtEpoch(uint32_t epoch, char* buf, size_t len)
{
    if (epoch == 0) { snprintf(buf, len, "(time unknown)     "); return; }
    time_t t = epoch;
    struct tm tm;
    gmtime_r(&t, &tm);                       // independent of TZ env var
    strftime(buf, len, "%Y-%m-%d %H:%M:%SZ", &tm);
}

static void fmtUptime(uint32_t s, char* buf, size_t len)
{
    snprintf(buf, len, "%ud %02u:%02u:%02u",
             s / 86400, (s / 3600) % 24, (s / 60) % 60, s % 60);
}

static const char* resetName(int r)
{
    switch (r) {
        case ESP_RST_POWERON:   return "POWERON (power applied)";
        case ESP_RST_EXT:       return "EXT (reset pin)";
        case ESP_RST_SW:        return "SW (software restart)";
        case ESP_RST_PANIC:     return "PANIC (exception/abort)";
        case ESP_RST_INT_WDT:   return "INT_WDT (interrupt watchdog)";
        case ESP_RST_TASK_WDT:  return "TASK_WDT (task watchdog)";
        case ESP_RST_WDT:       return "WDT (other watchdog)";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT (supply voltage dip)";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "UNKNOWN";
    }
}

static void updateCrumb()
{
    crumb.magic    = MAGIC;
    crumb.uptimeS  = millis() / 1000;
    crumb.freeHeap = ESP.getFreeHeap();
    crumb.minHeap  = ESP.getMinFreeHeap();
    crumb.maxAlloc = ESP.getMaxAllocHeap();
    uint32_t e = nowEpoch();
    if (e) crumb.epoch = e;
    crumb.check    = crumbCheck(crumb);
}

// =============================================================================
// Event log
// =============================================================================
void diagLog(const char* fmt, ...)
{
    Event& ev = events.e[events.head];
    ev.epoch   = nowEpoch();
    ev.uptimeS = millis() / 1000;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ev.msg, sizeof(ev.msg), fmt, ap);
    va_end(ap);

    events.head = (events.head + 1) % EVENT_LEN;
    if (events.count < EVENT_LEN) events.count++;

    Serial.printf("[Log] %s\n", ev.msg);
}

[[noreturn]] void diagRestart(const char* cause)
{
    diagLog("Restart requested: %s", cause);
    updateCrumb();
    strlcpy(crumb.cause, cause, sizeof(crumb.cause));
    crumb.check = crumbCheck(crumb);
    Serial.flush();
    // Leave the network cleanly so the router drops our association now.
    // Otherwise it can still think we're connected when we come back up,
    // the first reconnect fails, and WiFiManager opens the setup portal.
    WiFi.disconnect(true, false);        // wifi off, keep saved credentials
    delay(200);
    ESP.restart();
    while (true) {}
}

// =============================================================================
// Boot: record why we restarted
// =============================================================================
static void captureCrash(BootRecord& rec)
{
    rec.hasCrash = false;
    int r = rec.resetReason;
    if (r != ESP_RST_PANIC && r != ESP_RST_INT_WDT &&
        r != ESP_RST_TASK_WDT && r != ESP_RST_WDT) {
        return;   // any core dump in flash is from an older crash
    }
    if (esp_core_dump_image_check() != ESP_OK) return;

    esp_core_dump_summary_t s;
    if (esp_core_dump_get_summary(&s) != ESP_OK) return;

    rec.hasCrash  = true;
    strlcpy(rec.crashTask, s.exc_task, sizeof(rec.crashTask));
    rec.crashPC   = s.exc_pc;
    rec.excCause  = s.ex_info.exc_cause;
    rec.excVaddr  = s.ex_info.exc_vaddr;
    rec.btDepth   = min<uint32_t>(s.exc_bt_info.depth, 16);
    rec.btCorrupt = s.exc_bt_info.corrupted;
    memcpy(rec.bt, s.exc_bt_info.bt, sizeof(uint32_t) * rec.btDepth);
}

void diagBegin()
{
    memset(&thisBoot, 0, sizeof(thisBoot));
    thisBoot.resetReason = (uint8_t)esp_reset_reason();

    // Previous session's breadcrumb (only trustworthy if checksum matches).
    if (crumbValid() && thisBoot.resetReason != ESP_RST_POWERON) {
        thisBoot.prevValid    = true;
        thisBoot.prevUptimeS  = crumb.uptimeS;
        thisBoot.prevFreeHeap = crumb.freeHeap;
        thisBoot.prevMinHeap  = crumb.minHeap;
        thisBoot.prevMaxAlloc = crumb.maxAlloc;
        thisBoot.prevEpoch    = crumb.epoch;
        strlcpy(thisBoot.cause, crumb.cause, sizeof(thisBoot.cause));
    }
    memset(&crumb, 0, sizeof(crumb));
    updateCrumb();

    // Event ring: reset if garbage (e.g. after power-on).
    if (events.magic != MAGIC || events.head >= EVENT_LEN ||
        events.count > EVENT_LEN) {
        memset(&events, 0, sizeof(events));
        events.magic = MAGIC;
    }

    captureCrash(thisBoot);

    // Append to NVS history ring.
    Preferences p;
    p.begin("diag", false);
    bootNo = p.getUInt("boots", 0) + 1;
    thisBoot.bootNo = bootNo;
    char key[8];
    snprintf(key, sizeof(key), "b%u", (unsigned)(bootNo % HISTORY_LEN));
    p.putBytes(key, &thisBoot, sizeof(thisBoot));
    p.putUInt("boots", bootNo);
    p.end();

    diagLog("Boot #%u, reset: %s%s%s", bootNo,
            resetName(thisBoot.resetReason),
            thisBoot.cause[0] ? " / " : "", thisBoot.cause);
    if (thisBoot.hasCrash) {
        diagLog("Crash in task '%s' at PC 0x%08x",
                thisBoot.crashTask, thisBoot.crashPC);
    }
}

// =============================================================================
// HTTP handlers
// =============================================================================
static void appendRecord(String& out, const BootRecord& r)
{
    char a[32], b[32], line[160];
    snprintf(line, sizeof(line), "Boot #%u  reset=%s%s%s\n",
             r.bootNo, resetName(r.resetReason),
             r.cause[0] ? "  cause=" : "", r.cause);
    out += line;
    if (r.prevValid) {
        fmtEpoch(r.prevEpoch, a, sizeof(a));
        fmtUptime(r.prevUptimeS, b, sizeof(b));
        snprintf(line, sizeof(line),
                 "    before reset: ~%s  uptime %s\n"
                 "    heap free=%u min=%u largest=%u\n",
                 a, b, r.prevFreeHeap, r.prevMinHeap, r.prevMaxAlloc);
        out += line;
    }
    if (r.hasCrash) {
        snprintf(line, sizeof(line),
                 "    CRASH task='%s' PC=0x%08x EXCCAUSE=%u EXCVADDR=0x%08x\n"
                 "    Backtrace%s:",
                 r.crashTask, r.crashPC, r.excCause, r.excVaddr,
                 r.btCorrupt ? " (CORRUPTED)" : "");
        out += line;
        for (int i = 0; i < r.btDepth; i++) {
            snprintf(line, sizeof(line), " 0x%08x", r.bt[i]);
            out += line;
        }
        out += "\n";
    }
}

static void handleRoot()
{
    String out;
    out.reserve(6000);
    char a[32], b[32], line[400];

    fmtEpoch(nowEpoch(), a, sizeof(a));
    fmtUptime(millis() / 1000, b, sizeof(b));
    snprintf(line, sizeof(line),
             "World Time Clock diagnostics\n"
             "============================\n"
             "Now:     %s\nUptime:  %s\nBoot #:  %u\n"
             "Heap:    free=%u  min=%u  largest=%u\n"
             "WiFi:    %s  RSSI %d dBm\n"
             "Build:   %s\n\n",
             a, b, bootNo,
             ESP.getFreeHeap(), ESP.getMinFreeHeap(), ESP.getMaxAllocHeap(),
             WiFi.SSID().c_str(), WiFi.RSSI(), BUILD_STAMP);
    out += line;

    out += "Boot history (newest first)\n---------------------------\n";
    Preferences p;
    p.begin("diag", true);
    for (int i = 0; i < HISTORY_LEN && (int)bootNo - i >= 1; i++) {
        uint32_t n = bootNo - i;
        char key[8];
        snprintf(key, sizeof(key), "b%u", (unsigned)(n % HISTORY_LEN));
        BootRecord r;
        if (p.getBytes(key, &r, sizeof(r)) == sizeof(r) && r.bootNo == n) {
            appendRecord(out, r);
        }
    }
    p.end();

    out += "\nEvent log (oldest first; survives soft resets, not power-off)\n"
           "-------------------------------------------------------------\n";
    int start = (events.head + EVENT_LEN - events.count) % EVENT_LEN;
    for (int i = 0; i < events.count; i++) {
        Event& ev = events.e[(start + i) % EVENT_LEN];
        ev.msg[EVENT_MSG_LEN - 1] = '\0';
        fmtEpoch(ev.epoch, a, sizeof(a));
        fmtUptime(ev.uptimeS, b, sizeof(b));
        snprintf(line, sizeof(line), "%s  [up %s]  %s\n", a, b, ev.msg);
        out += line;
    }

    out += "\nEndpoints:\n"
           "  GET  /coredump      download last crash core dump (ELF)\n"
           "  POST /clear         wipe boot history, event log, core dump\n"
           "  POST /wifi/reset    erase saved WiFi, reboot to setup portal\n"
           "                      (needs -d password=<OTA password>)\n";

    out += "\nDecode a backtrace with:\n"
           "  ~/.platformio/packages/toolchain-xtensa-esp32/bin/"
           "xtensa-esp32-elf-addr2line -pfiaC -e "
           ".pio/build/esp32dev/firmware.elf <addresses...>\n";

    server.send(200, "text/plain; charset=utf-8", out);
}

static void handleCoreDump()
{
    size_t addr = 0, size = 0;
    const esp_partition_t* part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
    if (!part || esp_core_dump_image_check() != ESP_OK ||
        esp_core_dump_image_get(&addr, &size) != ESP_OK || size == 0) {
        server.send(404, "text/plain", "No core dump stored\n");
        return;
    }
    server.sendHeader("Content-Disposition",
                      "attachment; filename=\"coredump.bin\"");
    server.setContentLength(size);
    server.send(200, "application/octet-stream", "");

    static uint8_t buf[1024];
    size_t off = addr - part->address;
    for (size_t done = 0; done < size; ) {
        size_t n = min(sizeof(buf), size - done);
        if (esp_partition_read(part, off + done, buf, n) != ESP_OK) break;
        server.client().write(buf, n);
        done += n;
    }
}

static void handleClear()
{
    Preferences p;
    p.begin("diag", false);
    p.clear();
    p.end();
    esp_core_dump_image_erase();
    memset(&events, 0, sizeof(events));
    events.magic = MAGIC;
    bootNo = 0;
    server.send(200, "text/plain", "Diagnostics cleared\n");
}

// =============================================================================
// Network firmware updates (ArduinoOTA)
// Password comes from the WORLDCLOCK_OTA_PASSWORD environment variable at
// build time (see platformio.ini) so it never lands in the repo.
// =============================================================================
#ifndef OTA_PASSWORD
#define OTA_PASSWORD ""
#endif
static_assert(sizeof(OTA_PASSWORD) > 1,
              "Set WORLDCLOCK_OTA_PASSWORD in your environment before building");

static void startOTA()
{
    ArduinoOTA.setHostname(MDNS_NAME);   // also starts mDNS under this name
    ArduinoOTA.setPassword(OTA_PASSWORD);

    ArduinoOTA.onStart([]() {
        diagLog("OTA update started");
    });
    // Reboot ourselves (via diagRestart) rather than letting ArduinoOTA do a
    // bare ESP.restart(), so WiFi is shut down cleanly first. The uploader
    // has already been sent "OK" by the time onEnd runs.
    ArduinoOTA.setRebootOnSuccess(false);
    ArduinoOTA.onEnd([]() {
        diagLog("OTA update complete, rebooting");
        diagRestart("ota-update");
    });
    ArduinoOTA.onError([](ota_error_t err) {
        diagLog("OTA update failed, error %u", (unsigned)err);
    });
    ArduinoOTA.begin();
}

// =============================================================================
// WiFi re-provisioning
// WiFiManager only opens its setup portal when the saved network can't be
// reached, so there's otherwise no way to switch networks while the current
// one still works.  This erases the saved credentials and reboots; on the next
// boot WiFiManager finds none and opens the "WorldClock-AP" portal.
// Protected by the OTA password:
//   curl -X POST -d password=... http://worldclock.local/wifi/reset
// =============================================================================
static void handleWiFiReset()
{
    if (server.arg("password") != OTA_PASSWORD) {
        diagLog("WiFi reset refused: bad password");
        server.send(403, "text/plain", "Forbidden: wrong or missing password\n");
        return;
    }
    server.send(200, "text/plain",
                "Saved WiFi erased. Rebooting into setup portal:\n"
                "join WiFi \"WorldClock-AP\" and browse to 192.168.4.1\n");
    delay(500);                          // let the response reach the client
    WiFi.disconnect(true, true);         // wifi off + erase stored credentials
    diagRestart("wifi-reset");
}

void diagStartServer()
{
    if (serverUp) return;
    startOTA();
    MDNS.addService("http", "tcp", 80);
    server.on("/", HTTP_GET, handleRoot);
    server.on("/coredump", HTTP_GET, handleCoreDump);
    server.on("/clear", HTTP_POST, handleClear);
    server.on("/wifi/reset", HTTP_POST, handleWiFiReset);
    server.begin();
    serverUp = true;
    diagLog("Diagnostics at http://%s.local/ (%s)", MDNS_NAME,
            WiFi.localIP().toString().c_str());
}

// =============================================================================
// Periodic work
// =============================================================================
void diagLoop()
{
    uint32_t ms = millis();
    if (ms - lastCrumbMs >= 1000) {
        lastCrumbMs = ms;
        updateCrumb();
    }
    if (ms - lastHeapEvt >= HEAP_EVENT_MS) {
        lastHeapEvt = ms;
        diagLog("Heap free=%u min=%u largest=%u",
                ESP.getFreeHeap(), ESP.getMinFreeHeap(), ESP.getMaxAllocHeap());
    }
    if (serverUp) {
        server.handleClient();
        ArduinoOTA.handle();
    }
}
