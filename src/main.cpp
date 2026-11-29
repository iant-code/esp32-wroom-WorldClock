// =============================================================================
// World Time Clock — ESP32 WROOM
//
// Display layout (20×4 LCD, static — all zones visible simultaneously):
//
//   ┌────────────────────┐
//   │  Sun 07 Jun 2026   │  ← UTC date, centred
//   │London: 21:10:02 BST│  ← London HH:MM:SS + live TZ abbreviation
//   │ 08:34   05:34  04:34│  ← EST / MST / PST  (HH:MM)
//   │  EDT    MDT    PDT │  ← TZ abbreviations, centred under their times
//   └────────────────────┘
//
// I2C address is detected automatically at start-up (0x27 / 0x3F preferred).
// WiFiManager opens a captive portal ("WorldClock-AP") when no saved network
// is reachable; portal times out after 3 minutes and the device restarts.
// =============================================================================

#include <Arduino.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <time.h>
#include "diag.h"

// ── Hardware ─────────────────────────────────────────────────────────────────
static constexpr int  SDA_PIN   = 21;
static constexpr int  SCL_PIN   = 22;
static constexpr int  LCD_COLS  = 20;
static constexpr int  LCD_ROWS  = 4;

// ── Timing ───────────────────────────────────────────────────────────────────
static constexpr uint32_t WIFI_PORTAL_TIMEOUT_S = 180;   // captive portal life
// Restart if WiFi is gone this long. Before the first NTP sync there is no
// valid time to show, so give up quickly; once synced, the RTC keeps the
// clock running on its own, so ride out outages for up to 6 hours.
static constexpr uint32_t WIFI_LOSS_RESTART_S        = 120;
static constexpr uint32_t WIFI_LOSS_RESTART_SYNCED_S = 6UL * 3600UL;
static constexpr uint32_t WIFI_RECONNECT_INTERVAL_MS = 60000;  // retry cadence
static constexpr uint32_t DISPLAY_REFRESH_MS    = 1000;  // clock update rate

// ── NTP ──────────────────────────────────────────────────────────────────────
static const char* NTP_SERVER1 = "pool.ntp.org";
static const char* NTP_SERVER2 = "time.nist.gov";

// POSIX TZ strings — DST transitions are handled automatically
static const char* TZ_LON = "GMT0BST,M3.5.0/1,M10.5.0";  // London  GMT / BST
static const char* TZ_EST = "EST5EDT,M3.2.0,M11.1.0";     // US Eastern  EST / EDT
static const char* TZ_MST = "MST7MDT,M3.2.0,M11.1.0";     // US Mountain MST / MDT
static const char* TZ_PST = "PST8PDT,M3.2.0,M11.1.0";     // US Pacific  PST / PDT

// ── Globals ───────────────────────────────────────────────────────────────────
static LiquidCrystal_I2C* lcd          = nullptr;
static bool               ntpSynced    = false;
static bool               wifiWasLost  = false;
static uint32_t           wifiLostAt   = 0;

// =============================================================================
// I2C address scanner
// Checks preferred LCD backpack addresses first, then scans the full bus.
// Returns the first responding address, or 0 if nothing found.
// =============================================================================
static uint8_t scanI2C()
{
    static const uint8_t preferred[] = { 0x27, 0x3F };
    for (uint8_t addr : preferred) {
        Wire.beginTransmission(addr);
        if (Wire.endTransmission() == 0) return addr;
    }
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
        Wire.beginTransmission(addr);
        if (Wire.endTransmission() == 0) return addr;
    }
    return 0;
}

// =============================================================================
// LCD initialisation
// =============================================================================
static void initLCD()
{
    Wire.begin(SDA_PIN, SCL_PIN);
    uint8_t addr = scanI2C();
    if (addr == 0) {
        Serial.println("[LCD] No I2C device found — defaulting to 0x27");
        addr = 0x27;
    } else {
        Serial.printf("[LCD] Found at 0x%02X\n", addr);
    }
    lcd = new LiquidCrystal_I2C(addr, LCD_COLS, LCD_ROWS);
    lcd->init();
    lcd->backlight();
}

// =============================================================================
// WiFiManager AP callback — shown while the captive portal is active
// =============================================================================
static void apCallback(WiFiManager* /*wm*/)
{
    lcd->clear();
    lcd->setCursor(0, 0); lcd->print("  WiFi Setup Mode   ");
    lcd->setCursor(0, 1); lcd->print("Connect your device ");
    lcd->setCursor(0, 2); lcd->print("SSID: WorldClock-AP ");
    lcd->setCursor(0, 3); lcd->print("Then: 192.168.4.1   ");
    Serial.println("[WiFi] Captive portal open");
}

// =============================================================================
// WiFi initialisation via WiFiManager
// On first boot (or after moving to a new location) the device creates an AP
// named "WorldClock-AP".  Connect to it and browse to 192.168.4.1 to enter
// the target SSID/password.  The portal closes after WIFI_PORTAL_TIMEOUT_S
// seconds if unconfigured, then the device restarts and tries again.
// =============================================================================
static void initWiFi()
{
    lcd->clear();
    lcd->setCursor(0, 0); lcd->print("  World Time Clock  ");
    lcd->setCursor(0, 1); lcd->print("  Connecting WiFi   ");

    WiFiManager wm;
    wm.setConfigPortalTimeout(WIFI_PORTAL_TIMEOUT_S);
    wm.setAPCallback(apCallback);
    // The default is a single attempt, after which the portal opens. With a
    // weak signal one failed attempt is common, so try harder first.
    wm.setConnectRetries(5);
    wm.setConnectTimeout(20);            // seconds per attempt
    wm.setCleanConnect(true);            // disconnect before each attempt

    if (!wm.autoConnect("WorldClock-AP")) {
        // Portal timed out without a successful connection.
        lcd->clear();
        lcd->setCursor(0, 0); lcd->print("WiFi setup timed out");
        lcd->setCursor(0, 1); lcd->print("Restarting device...");
        Serial.println("[WiFi] Portal timed out — restarting");
        delay(3000);
        diagRestart("wifi-portal-timeout");
    }

    Serial.printf("[WiFi] Connected — IP: %s\n",
                  WiFi.localIP().toString().c_str());
    lcd->clear();
    lcd->setCursor(0, 0); lcd->print("  WiFi Connected!   ");
    lcd->setCursor(0, 1); lcd->print(WiFi.localIP().toString().c_str());
    delay(2000);
}

// =============================================================================
// NTP synchronisation
// Configures SNTP to keep the ESP32's RTC disciplined to UTC (offset 0).
// DST corrections are applied per-zone at display time using POSIX TZ strings.
// =============================================================================
static void syncNTP()
{
    lcd->clear();
    lcd->setCursor(0, 0); lcd->print("  Syncing NTP time  ");
    Serial.println("[NTP] Starting SNTP sync");

    // Offset 0/0 — we use TZ env var for per-zone DST, not the system offset.
    configTime(0, 0, NTP_SERVER1, NTP_SERVER2);

    struct tm info;
    char buf[LCD_COLS + 1];
    for (int attempt = 1; attempt <= 30; attempt++) {
        if (getLocalTime(&info, 1000)) {
            ntpSynced = true;
            diagLog("NTP sync OK");
            lcd->setCursor(0, 1); lcd->print("   NTP Synced OK!   ");
            delay(1500);
            return;
        }
        snprintf(buf, sizeof(buf), "  Attempt %2d / 30   ", attempt);
        lcd->setCursor(0, 1); lcd->print(buf);
    }

    // Sync failed — carry on; the NTP watchdog in loop() will retry.
    diagLog("NTP sync failed, will retry");
    lcd->setCursor(0, 1); lcd->print("  NTP sync failed!  ");
    delay(2000);
}

// =============================================================================
// Per-zone time helper
// Sets the POSIX TZ environment variable, forces tzset(), then reads localtime.
// All calls in updateDisplay() use the same underlying UTC epoch value
// so the displayed times are consistent within a single update cycle.
// =============================================================================
//
// NOTE: newlib's setenv() only reuses the existing "TZ=..." storage when the
// *current* value is at least as long as the new one; otherwise it mallocs a
// fresh block and leaks the old one.  Cycling between TZ strings of different
// lengths every second therefore leaked heap until the device crashed.
// To avoid that, we reserve one fixed-size TZ buffer once and overwrite it in
// place thereafter.
// =============================================================================
static constexpr size_t TZ_BUF_LEN = 63;   // longest POSIX TZ we'll ever set

static void setTZ(const char* posixTZ)
{
    static char* tzBuf = nullptr;
    if (tzBuf == nullptr) {
        char placeholder[TZ_BUF_LEN + 1];
        memset(placeholder, 'X', TZ_BUF_LEN);
        placeholder[TZ_BUF_LEN] = '\0';
        setenv("TZ", placeholder, 1);   // one-time allocation of full size
        tzBuf = getenv("TZ");           // points into that allocation
    }
    strncpy(tzBuf, posixTZ, TZ_BUF_LEN);
    tzBuf[TZ_BUF_LEN] = '\0';
    tzset();
}

static bool getZoneTime(const char* posixTZ, struct tm* result)
{
    setTZ(posixTZ);
    time_t now = time(nullptr);
    return localtime_r(&now, result) != nullptr;
}

// =============================================================================
// Splash screens shown while waiting for subsystems
// =============================================================================
static void showNoNTP()
{
    lcd->clear();
    lcd->setCursor(0, 0); lcd->print("  World Time Clock  ");
    lcd->setCursor(0, 1); lcd->print("  Waiting for NTP   ");
    lcd->setCursor(0, 2); lcd->print("  Check connection  ");
}

static void showWiFiLost()
{
    lcd->clear();
    lcd->setCursor(0, 0); lcd->print("  World Time Clock  ");
    lcd->setCursor(0, 1); lcd->print("   WiFi Lost...     ");
    lcd->setCursor(0, 2); lcd->print("  Reconnecting...   ");
}

// =============================================================================
// Main display update — called once per second
//
// Row 0: UTC date centred  "  Sun 07 Jun 2026   "  (20 chars)
// Row 1: London + abbr     "London: 21:10:02 BST"  (20 chars)
// Row 2: US times HH:MM    " 08:34   05:34  04:34"  (20 chars)
//                            EST↑     MST↑   PST↑
// Row 3: US TZ abbrs       "  EDT    MDT    PDT "  (20 chars)
// =============================================================================
static void updateDisplay()
{
    struct tm lonTime, estTime, mstTime, pstTime, utcTime;
    char      line[LCD_COLS + 1];
    char      lonAbbr[8], estAbbr[8], mstAbbr[8], pstAbbr[8];

    // Capture each zone's time AND abbreviation while TZ env var is still set
    // for that zone — strftime("%Z") reads the global TZ, not the struct tm.
    getZoneTime(TZ_LON, &lonTime);
    strftime(lonAbbr, sizeof(lonAbbr), "%Z", &lonTime);

    getZoneTime(TZ_EST, &estTime);
    strftime(estAbbr, sizeof(estAbbr), "%Z", &estTime);

    getZoneTime(TZ_MST, &mstTime);
    strftime(mstAbbr, sizeof(mstAbbr), "%Z", &mstTime);

    getZoneTime(TZ_PST, &pstTime);
    strftime(pstAbbr, sizeof(pstAbbr), "%Z", &pstTime);

    getZoneTime("UTC0", &utcTime);

    // ── Row 0: UTC date, centred ──────────────────────────────────────────────
    // "  %a %d %b %Y   " → "  Sun 07 Jun 2026   " (2+3+1+2+1+3+1+4+3 = 20)
    char dateLine[LCD_COLS + 1];
    strftime(dateLine, sizeof(dateLine), "  %a %d %b %Y   ", &utcTime);
    lcd->setCursor(0, 0);
    lcd->print(dateLine);

    // ── Row 1: London HH:MM:SS + live TZ abbreviation ────────────────────────
    // "London: %02d:%02d:%02d %.3s" → "London: 21:10:02 BST" (8+8+1+3 = 20)
    snprintf(line, sizeof(line), "London: %02d:%02d:%02d %.3s",
             lonTime.tm_hour, lonTime.tm_min, lonTime.tm_sec,
             lonAbbr);
    lcd->setCursor(0, 1);
    lcd->print(line);

    // ── Row 2: EST / MST / PST  HH:MM, evenly distributed ───────────────────
    // " %02d:%02d  %02d:%02d  %02d:%02d" → " 08:34  05:34  04:34" (1+5+2+5+2+5 = 20)
    snprintf(line, sizeof(line), " %02d:%02d  %02d:%02d  %02d:%02d",
             estTime.tm_hour, estTime.tm_min,
             mstTime.tm_hour, mstTime.tm_min,
             pstTime.tm_hour, pstTime.tm_min);
    lcd->setCursor(0, 2);
    lcd->print(line);

    // ── Row 3: TZ abbreviations centred under their row-2 times ──────────────
    // "  %-3.3s    %-3.3s    %-3.3s " → "  EDT    MDT    PDT " (2+3+4+3+4+3+1 = 20)
    // The final (otherwise blank) column shows '!' while WiFi is down.
    snprintf(line, sizeof(line), "  %-3.3s    %-3.3s    %-3.3s%c",
             estAbbr, mstAbbr, pstAbbr, wifiWasLost ? '!' : ' ');
    lcd->setCursor(0, 3);
    lcd->print(line);
}

// =============================================================================
// setup()
// =============================================================================
void setup()
{
    Serial.begin(115200);
    Serial.println("\n[Boot] World Time Clock starting");
    diagBegin();          // record why we (re)booted, before anything else

    initLCD();
    initWiFi();
    diagStartServer();    // http://worldclock.local/
    syncNTP();
}

// =============================================================================
// loop()
//
// Priority order:
//   1. WiFi watchdog  — restarts device via WiFiManager if WiFi is lost
//                       for more than WIFI_LOSS_RESTART_S seconds (before
//                       first NTP sync) or WIFI_LOSS_RESTART_SYNCED_S (after).
//                       Once synced, the clock keeps running during outages.
//   2. NTP watchdog   — retries NTP sync every 30 s until successful.
//   3. Display update — refreshes the clock face once per second.
// =============================================================================
void loop()
{
    diagLoop();

    // ── 1. WiFi watchdog ─────────────────────────────────────────────────────
    if (WiFi.status() != WL_CONNECTED) {
        static uint32_t lastReconnect = 0;
        if (!wifiWasLost) {
            wifiWasLost   = true;
            wifiLostAt    = millis();
            lastReconnect = millis();
            if (!ntpSynced) showWiFiLost();
            diagLog("WiFi connection lost");
        }
        // Built-in auto-reconnect can stall on long outages; nudge it.
        if (millis() - lastReconnect > WIFI_RECONNECT_INTERVAL_MS) {
            lastReconnect = millis();
            WiFi.reconnect();
        }
        // After the timeout with no WiFi, restart so that WiFiManager can
        // re-run and open the setup portal if the network has really gone.
        const uint32_t limitS = ntpSynced ? WIFI_LOSS_RESTART_SYNCED_S
                                          : WIFI_LOSS_RESTART_S;
        if ((millis() - wifiLostAt) > (limitS * 1000UL)) {
            diagRestart("wifi-lost-timeout");
        }
        if (!ntpSynced) {
            delay(1000);
            return;
        }
        // Time is already set: fall through and keep the clock face running.
    } else if (wifiWasLost) {
        wifiWasLost = false;
        diagLog("WiFi reconnected, RSSI %d dBm", WiFi.RSSI());
        syncNTP();   // re-discipline the clock after a gap
    }

    // ── 2. NTP watchdog ──────────────────────────────────────────────────────
    if (!ntpSynced) {
        static uint32_t lastNTPAttempt = 0;
        if (millis() - lastNTPAttempt > 30000UL) {
            lastNTPAttempt = millis();
            syncNTP();
        } else {
            showNoNTP();
            delay(1000);
        }
        return;
    }

    // ── 3. Clock display ─────────────────────────────────────────────────────
    static uint32_t lastRefresh = 0;
    if (millis() - lastRefresh >= DISPLAY_REFRESH_MS) {
        lastRefresh = millis();
        updateDisplay();
    }

    delay(10);   // don't spin flat-out; lets lower-priority tasks run
}
