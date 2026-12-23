// Capsule Radar — entry point / glue.
#include <Arduino.h>
#include <WiFi.h>
#include <vector>
#include <algorithm>                 // day records: sorted ICAO list
#include "config.h"
#include "web_input.h"              // strict parsing of numbers from the config page
#include "aircraft.h"
#include "geo.h"
#include "adsb_client.h"
#include "snapshot_gate.h"
#include "feed_watchdog.h"
#include "route.h"
#include "route_client.h"
#include "photo.h"
#include "photo_client.h"
#include "map_bg.h"                   // map under the radar (portable part)
#include "map_client.h"               // its tile downloads (core 0)
#include "quotes.h"                   // Spruch des Tages
#include "sky.h"                      // ISS: sun and satellite elevation
#include "dwd_client.h"               // Deutscher Wetterdienst: Warnungen, Gebietsprüfung
#include "net_fetch.h"                // ISS position (small JSON)
#include <ArduinoJson.h>
#include "user_photo.h"               // own photo for the photo page (LittleFS + PSRAM)
#include <LittleFS.h>
#include "weather.h"
#include "weather_client.h"
#include "wx_radar.h"
#include "wx_radar_client.h"
#include "cloud_image.h"
#include "cloud_image_client.h"
#include "radar_view.h"
#include "ui.h"
#include "display.h"                  // M0: CO5300 + LVGL bring-up
#include "imu_qmi8658.h"             // face-down sleep: accelerometer reads
#include "facedown_sleep.h"          // face-down sleep: the decision
#include "gps.h"                     // LC76G GNSS (-G variant only)
#include "battery.h"                 // AXP2101 battery gauge
#include "rtc_pcf85063.h"            // PCF85063 RTC (offline clock + date)
#include "audio.h"                   // ES8311 alert pings
#include <set>                       // audio: track which contacts are in range
#include <string>
#include <WiFiManager.h>             // captive portal
#include <Preferences.h>            // NVS (persist theme/settings)
#include <time.h>                   // NTP/RTC clock + date
#include <esp_sntp.h>               // SNTP sync callback: a REAL NTP fix (not just a plausible epoch)
#include <WebServer.h>              // configuration web page
#include <ESPmDNS.h>                // http://DEVICE_HOSTNAME.local (config.h)
#include <ArduinoOTA.h>             // OTA firmware update over WiFi (PlatformIO/espota)
#include <Update.h>                 // browser OTA: self-flash an uploaded .bin
#include <esp_heap_caps.h>          // largest-free-block metric (heap health)
#include <esp_wifi.h>               // WiFi driver control (reset must survive the reboot)
#include <nvs.h>                    // erase the driver's "nvs.net80211" namespace (WiFi reset)
#include <mbedtls/platform.h>       // route mbedTLS allocations to PSRAM

// mbedTLS allocates from internal RAM by default (the prebuilt core has
// CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC). Its ~16 KB record buffers, allocated and freed on
// every HTTPS fetch, fragment the internal heap until a handshake can't find a
// contiguous block (-32512) and the feed freezes. Put them in PSRAM instead, the same
// as ESP-IDF's CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC; fall back to internal RAM if needed.
static void *tls_calloc(size_t n, size_t size) {
    return heap_caps_calloc_prefer(n, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
static void tls_free(void *p) { heap_caps_free(p); }

// ---- shared state ----
static std::vector<Aircraft> g_aircraft;      // latest snapshot
static SemaphoreHandle_t     g_ac_mutex;      // guards g_aircraft
static volatile bool         g_acDirty = false; // set when a new snapshot is ready
static AdsbClient            g_adsb;
static RadarSettings         g_settings;
static WiFiManager           g_wm;
static int                   g_brightnessDay = BRIGHTNESS_DEFAULT;   // user brightness (web/NVS)
static int                   g_volume = 60;                          // alert volume 0..100 (web/NVS)
static bool                  g_muted  = false;                       // mute alert pings
static int                   g_alertMode = 2;                        // 0=off 1=emergencies 2=new+emergencies (web/NVS)
static float                 g_proximityKm = 0.0f;                   // proximity alert radius, km (0=off) (web/NVS)
static uint32_t              g_idleDimMs = IDLE_DIM_MS;              // dim after this idle time (0 = never)
static bool                  g_fdSleep = true;                       // face-down sleep (screen off) on/off (web/NVS)
static bool                  g_clockOn = true;                       // idle clock instead of the idle dim (web/NVS)
static bool                  g_showSweep = true;                     // rotating sweep line on/off (web/NVS)
static int                   g_units = 1;                            // 0=Aviation 1=Metric 2=Imperial (web/NVS); DE: metric by default
static int                   g_tempUnit = 0;                         // weather temp: 0=follow Units 1=°C 2=°F (web/NVS)
static bool                  g_showAirports = true;                  // airport markers on/off (web/NVS)
static bool                  g_hideGround   = false;                 // skip on-ground aircraft in the feed (web/NVS)
static int                   g_minAltFt     = 0;                     // only show aircraft above this altitude, ft (0 = off) (web/NVS)
static int                   g_maxAltFt     = 0;                     // only show aircraft below this altitude, ft (0 = off) (web/NVS)
static int                   g_lastView     = 0;                     // last active view (0 radar/1 list/2 stats/3 weather) (NVS)
static bool                  g_bootedIntoPortal = false;             // saved WiFi absent at boot (e.g. car hotspot not up yet)
static bool                  g_quoteOn = true;                       // Spruch des Tages (NVS "quote")
static bool                  g_overheadOn = true;                    // "Gerade über dir" (NVS "overhead")
static bool                  g_issOn = true;                         // ISS-Überflug melden (NVS "iss")
static int                   g_nightMode = 1;                        // 0 off, 1 = 22-7, 2 = 23-6, 3 = 21-8 (NVS "night")
static volatile bool         g_night = false;                        // inside the night window right now
static long                  g_quoteDone = 0;                        // date (YYYYMMDD) whose quote was confirmed with OK
static long                  g_quoteShowing = 0;                     // date of the quote on screen now
static String                g_cartoKey;                             // optional CARTO basemap key (web page); empty = OpenStreetMap
static int                   g_mapMode = 1;                          // map under the radar: 0 off, 1 dark, 2 bright (NVS "mapmode")
static bool                  g_wifiOff = false;                      // WLAN switched off on the settings page (until the next boot)
static uint32_t              g_addingWifiUntil = 0;                  // portal opened to ADD a network: no background reconnects till then
static bool                  g_milOnly      = false;                 // only show military-flagged aircraft (web/NVS)
static int                   g_rotation = 0;                         // clockwise display rotation, 0..359° (web/NVS)
static bool                  g_useGps = false;                       // auto-set home from the LC76G GPS (-G variant) (web/NVS)
static int                   g_trailLen = 2;                         // aircraft trails 0=off 1=short 2=med 3=long (web/NVS)
static int                   g_maxAc = 20;                           // max aircraft drawn on the scope (web/NVS)
static bool                  g_bigText = false;                      // accessibility: large fonts (web/NVS, applied at boot)
static volatile bool         g_onBattery = false;                    // discharging (set on core 1, read on core 0)
static volatile bool         g_rtcSyncPending = false;               // SNTP synced: RTC should be rewritten on core 1
static std::vector<Aircraft> g_snap;                                 // last snapshot (instant re-render on zoom)
static volatile bool         g_requery = false;                      // range changed -> adsb_task re-begins
static float                 g_requeryKm = 0.0f;
static double                g_queryLat = 0, g_queryLon = 0;         // feed query centre (home, or the followed plane)
static String                g_followHex;                            // aircraft being followed ("" = none)
static double                g_followLat = 0, g_followLon = 0;       // radar centre while following
static uint32_t              g_followSeenMs = 0;                     // last time it was in the feed
static volatile bool         g_feedOk = true;                        // ADS-B feed healthy? (HUD warning)
static volatile uint32_t     g_lastFeedOkMs = 0;                     // millis() of the last good poll (HUD staleness)
static volatile uint32_t     g_powerOffAtMs = 0;                     // !=0: AXP2101 power-off when millis() reaches it
static volatile uint32_t     g_rebootAtMs = 0;                       // !=0: reboot when millis() reaches it (clean start after WiFi config)
static bool                  g_pmicOk = false;                       // AXP2101 answered (powers the power-off paths)
static bool                  g_photoBlocked = false;                 // /photo: refused at START (cross-site)
static bool                  g_photoSeen = false;                    // /photo: a file part actually arrived
static bool                  g_updateBlocked = false;                // /update: refused at START (cross-site), 403 sent on completion
static bool                  g_updateDone = false;                   // /update: Update.end() succeeded -> the completion handler may reboot
static String                g_tz = TZ_STR;                          // POSIX timezone (web-configurable, NVS); applied via configTzTime
static volatile bool         g_weatherDirty = false;
static volatile bool         g_warnDirty = false;                    // new DWD warnings stored (core 0 -> 1)
static volatile int          g_wxKm = WX_ZOOM_DEFAULT_KM;            // Regenradar-Zoom (NVS "wxkm")
static int                   g_battOff = BATT_OFF_DEFAULT;           // Bildschirm aus (Akku): Index (NVS "battoff")
static bool                  g_battDark = false;                     // screen off by the battery saver
static bool                  g_viewAuto = false;                     // page switched for the idle clock: don't remember it
static volatile bool         g_wxRefetch = false;                    // zoom changed: fetch the radar now
static volatile int          g_wxView = -1;                          // ui_weather_view(), set on core 1
static volatile bool         g_wxRadarDirty = false;
static volatile bool         g_cloudImageDirty = false;

// Web-selectable time zones (label + POSIX TZ). The <option> value is the index; the save
// handler maps it back to the POSIX string stored in NVS and used by configTzTime at boot.
// (Index avoids putting POSIX strings with '<>' / ',' into HTML attributes.)
// offMin = standard (winter) UTC offset in minutes; dst = 1 if the zone observes DST.
// The web page uses these to auto-pick the visitor's zone from their browser clock.
static const struct { const char *label; const char *tz; int offMin; int dst; } TZOPTS[] = {
    {"UTC",                      "UTC0",                              0, 0},
    {"London / Lissabon",       "GMT0BST,M3.5.0/1,M10.5.0",          0, 1},
    {"Berlin / Wien / Zürich",   "CET-1CEST,M3.5.0,M10.5.0/3",       60, 1},
    {"Athen / Helsinki",        "EET-2EEST,M3.5.0/3,M10.5.0/4",     120, 1},
    {"Istanbul / Moskau",       "<+03>-3",                          180, 0},
    {"New York (US-Ostküste)",    "EST5EDT,M3.2.0,M11.1.0",          -300, 1},
    {"Chicago (US-Zentral)",     "CST6CDT,M3.2.0,M11.1.0",          -360, 1},
    {"Denver (US-Mountain)",     "MST7MDT,M3.2.0,M11.1.0",          -420, 1},
    {"Phoenix (Arizona)",        "MST7",                            -420, 0},
    {"Los Angeles (US-Westküste)", "PST8PDT,M3.2.0,M11.1.0",          -480, 1},
    {"Anchorage (Alaska)",       "AKST9AKDT,M3.2.0,M11.1.0",        -540, 1},
    {"Honolulu (Hawaii)",        "HST10",                           -600, 0},
    {"Argentinien / Brasilien (O)",   "<-03>3",                          -180, 0},
    {"Indien (IST)",              "<+0530>-5:30",                     330, 0},
    {"China / Singapore",        "<+08>-8",                          480, 0},
    {"Japan / Korea",            "JST-9",                            540, 0},
    {"Sydney (AU-Ost)",      "AEST-10AEDT,M10.1.0,M4.1.0/3",     600, 1},
    {"Auckland (NZ)",            "NZST-12NZDT,M9.5.0,M4.1.0/3",      720, 1},
};
static const int TZOPTS_N = sizeof(TZOPTS) / sizeof(TZOPTS[0]);

// ---- networking task (core 0): fetch + parse, never touches the display ----
static void iss_service();   // ISS position (defined with the ISS code further down)

static void adsb_task(void*) {
    std::vector<Aircraft> fresh;
    AircraftSnapshotGate snapshotGate;
    bool retainingEmptySnapshot = false;
    bool wasConnected = false;
    uint32_t lastPoll = 0;
    uint32_t nextWeatherAt = UINT32_MAX;       // armed five seconds after WiFi connects
    uint32_t nextWarnAt = UINT32_MAX;          // DWD warnings (Germany only), armed with the weather
    uint32_t nextWxRadarAt = UINT32_MAX;
    uint32_t nextCloudImageAt = UINT32_MAX;
    FeedWatchdog watchdog(millis());         // self-heal: see feed_watchdog.h
    for (;;) {
        user_photo_service();                  // own photo: decode on this core (TJpgDec lives here)
        const bool conn = (WiFi.status() == WL_CONNECTED);
        if (conn && !wasConnected) {
            // disable WiFi modem power-save: on a mains-powered desk gadget it just adds latency
            // and makes RSSI bounce (feed goes stale -> amber bars) even sitting next to the router.
            WiFi.setSleep(g_onBattery);           // modem sleep only on battery (see powerTick)
            Serial.printf("[adsb] WiFi up, IP %s (AP %s, ch %d, %d dBm)\n",
                          WiFi.localIP().toString().c_str(), WiFi.BSSIDstr().c_str(),
                          (int)WiFi.channel(), (int)WiFi.RSSI());
            configTzTime(g_tz.c_str(), "pool.ntp.org", "time.nist.gov");  // local time (web-configurable TZ)
            Serial.println("[web] config: http://" DEVICE_HOSTNAME ".local/  (or the IP above)");
            nextWeatherAt = millis() + 5000UL; // let the first ADS-B poll complete before weather TLS
            nextWarnAt = millis() + 15000UL;
            nextCloudImageAt = millis() + 15000UL;
            nextWxRadarAt = millis() + 12000UL;
            // mDNS + OTA are started on core 1 (loop) to keep all mDNS use on one core
        }
        wasConnected = conn;
        // Self-heal: reboot at once for a fragmented internal heap starving TLS, and as a
        // last resort after ADSB_STUCK_HARD_MS whatever the heap says. Not for refusals or
        // a short internet outage behind working WiFi (see feed_watchdog.h).
        if (const uint32_t answeredMs = g_adsb.lastResponseMs()) watchdog.onAnswer(answeredMs);
        switch (watchdog.check(conn, millis(), g_adsb.allParked(), [] {
                    return (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL); })) {
            case FeedWatchdog::RESTART:
                Serial.printf("[adsb] feed stuck >%us and internal heap fragmented -> restarting to recover\n",
                              (unsigned)(ADSB_STUCK_MS / 1000));
                delay(100);
                ESP.restart();
                break;
            case FeedWatchdog::RESTART_LONG:
                Serial.printf("[adsb] feed stuck >%u min with WiFi up -> restarting as a last resort\n",
                              (unsigned)(ADSB_STUCK_HARD_MS / 60000UL));
                delay(100);
                ESP.restart();
                break;
            case FeedWatchdog::LOG_STUCK:
                Serial.printf("[adsb] feed stuck >%us with WiFi up (no internet?); heap OK, staying up\n",
                              (unsigned)(ADSB_STUCK_MS / 1000));
                break;
            case FeedWatchdog::NONE:
                break;
        }
        if (g_requery) {                          // display range changed (double-tap zoom)
            g_adsb.begin(g_queryLat, g_queryLon, g_requeryKm);   // home, or the plane being followed
            g_requery = false;
            lastPoll = 0;                         // poll immediately at the new radius
        }
        if (conn) {
            // The live aircraft feed is the primary job, so poll FIRST every cycle. That keeps
            // it refreshing even while the user taps around — a slow route/photo lookup (below)
            // can block this single network task, so it must never get ahead of the feed.
            const uint32_t nowMs = millis();
            const uint32_t pollInterval = g_onBattery ? POLL_INTERVAL_BATTERY_MS : POLL_INTERVAL_MS;
            if (lastPoll == 0 || nowMs - lastPoll >= pollInterval) {  // aircraft feed
                lastPoll = nowMs;
                static int failCount = 0;
                // poll() tries the fallback provider after a primary failure; keep the HUD
                // healthy through isolated misses and warn only after a sustained outage.
                if (g_adsb.poll(fresh)) {
                    Serial.printf("[adsb] fetched %u aircraft from %s\n", (unsigned)fresh.size(), g_adsb.lastHost());
                    failCount = 0;
                    g_feedOk = true;
                    const uint32_t receivedMs = millis();
                    watchdog.onPoll(FeedWatchdog::FETCHED, receivedMs);
                    g_lastFeedOkMs = receivedMs;      // HUD: mark data as fresh

                    const bool publish = snapshotGate.shouldPublish(
                        !fresh.empty(), receivedMs, AC_STALE_MS);
                    if (!publish) {
                        if (!retainingEmptySnapshot) {
                            Serial.printf("[adsb] empty snapshot; retaining contacts for %u ms\n",
                                          (unsigned)AC_STALE_MS);
                            retainingEmptySnapshot = true;
                        }
                    } else {
                        if (retainingEmptySnapshot && fresh.empty())
                            Serial.println("[adsb] empty snapshot persisted; clearing stale contacts");
                        retainingEmptySnapshot = false;
                        if (xSemaphoreTake(g_ac_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
                            g_aircraft.swap(fresh);   // O(1) handoff: no per-Aircraft String copies under the lock
                            g_acDirty = true;
                            xSemaphoreGive(g_ac_mutex);
                        }
                    }
                } else if (g_adsb.lastPollSkipped()) {
                    // Every provider is parked or inside its spacing/silence window: we chose
                    // not to ask. Logging this each tick would bury the real errors, and
                    // counting it would show an outage warning for our own politeness.
                    // Prolonged silence still trips the warning, via the time check rather
                    // than a fail count. Not proof of life for the watchdog: nothing was sent.
                    watchdog.onPoll(FeedWatchdog::SKIPPED, nowMs);
                    if ((int32_t)(nowMs - g_adsb.lastOkMs()) > (int32_t)ADSB_FEED_STALE_MS)
                        g_feedOk = false;
                } else {
                    Serial.println("[adsb] poll failed");
                    watchdog.onPoll(FeedWatchdog::FAILED, nowMs);
                    if (++failCount >= 5) g_feedOk = false;   // sustained outage -> HUD warning
                }
            }
            // Forecasts change slowly. Fetch only after the live ADS-B poll has had priority.
            if ((int32_t)(nowMs - nextWeatherAt) >= 0) {
                Serial.printf("[weather] fetching %.5f, %.5f...\n",
                              g_settings.homeLat, g_settings.homeLon);
                WeatherSnapshot forecast;
                if (weather_fetch(g_settings.homeLat, g_settings.homeLon, forecast)) {
                    weather_store(forecast);
                    g_weatherDirty = true;
                    nextWeatherAt = millis() + WEATHER_REFRESH_MS;
                    Serial.println("[weather] forecast updated");
                } else {
                    nextWeatherAt = millis() + 60000UL;
                    Serial.println("[weather] fetch failed; retrying in 60s");
                }
            }
            // Amtliche Warnungen des DWD für den Standort (nur in Deutschland)
            if ((int32_t)(nowMs - nextWarnAt) >= 0) {
                if (!dwd_point_in_germany(g_settings.homeLat, g_settings.homeLon)) {
                    nextWarnAt = millis() + DWD_WARN_REFRESH_MS;
                } else {
                    WeatherWarnings wn;
                    if (dwd_warnings_fetch(g_settings.homeLat, g_settings.homeLon, wn)) {
                        weather_warn_store(wn);
                        g_warnDirty = true;
                        nextWarnAt = millis() + DWD_WARN_REFRESH_MS;
                        Serial.printf("[dwd] %d warning(s)%s%s\n", wn.count, wn.count ? ": " : "",
                                      wn.count ? wn.items[0].headline : "");
                    } else {
                        nextWarnAt = millis() + 120000UL;
                    }
                }
            }
            // Regenradar und Wolkenbild nur, solange ihre Ansicht offen ist (spart WLAN, Rechenzeit
            // und Akku); beim Öffnen sofort, wenn das letzte Bild älter als das Intervall ist.
            if (g_wxRefetch) { g_wxRefetch = false; nextWxRadarAt = nowMs; }   // new zoom step
            if (g_wxView == 0 && (int32_t)(nowMs - nextWxRadarAt) >= 0) {
                Serial.println("[wxradar] fetching latest frame...");
                if (wx_radar_fetch(g_settings.homeLat, g_settings.homeLon, g_wxKm)) {
                    g_wxRadarDirty = true;
                    nextWxRadarAt = millis() + WX_RADAR_REFRESH_MS;
                } else {
                    nextWxRadarAt = millis() + 60000UL;
                    Serial.println("[wxradar] fetch failed; retrying in 60s");
                }
            }
            if (g_wxView == 1 && (int32_t)(nowMs - nextCloudImageAt) >= 0) {
                Serial.println("[clouds] fetching EUMETSAT frame...");
                if (cloud_image_fetch(g_settings.homeLat, g_settings.homeLon)) {
                    g_cloudImageDirty = true;
                    nextCloudImageAt = millis() + CLOUD_IMAGE_REFRESH_MS;
                } else {
                    nextCloudImageAt = millis() + 60000UL;
                    Serial.println("[clouds] fetch failed; retrying in 60s");
                }
            }
            // Then the on-demand lookups for the selected aircraft. Their timeouts are kept
            // short (see photo_client / route_client) so a slow photo server can't freeze the
            // feed for long; the next loop iteration polls again as soon as they return.
            char wantCall[12];
            if (route_pending(wantCall, sizeof(wantCall))) {
                char from[40] = "", to[40] = "";
                if (route_cache_get(wantCall, from, sizeof(from), to, sizeof(to))) {
                    route_store(wantCall, from, to);                       // NVS hit, no network
                    Serial.printf("[route] %s (cache): '%s' -> '%s'\n", wantCall, from, to);
                } else if (route_fetch(wantCall, from, sizeof(from), to, sizeof(to))) {
                    route_store(wantCall, from, to);
                    route_cache_put(wantCall, from, to);                  // remember across reboots
                    Serial.printf("[route] %s (net): '%s' -> '%s'\n", wantCall, from, to);
                } else {
                    route_store(wantCall, from, to);   // empty -> don't refetch this session
                    Serial.printf("[route] %s: no route\n", wantCall);
                }
            }
            char wantHex[10];
            if (photo_pending(wantHex, sizeof(wantHex))) photo_fetch(wantHex);
            map_client_service(g_mapMode > 0);   // map under the radar: at most one tile per pass
            iss_service();                         // ISS: page shown, or after dark for the hint
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

static void loadSettings() {
    Preferences p;
    p.begin("capsuleradar", true);
    g_settings.homeLat = p.getDouble("homeLat", HOME_LAT_DEFAULT);
    g_settings.homeLon = p.getDouble("homeLon", HOME_LON_DEFAULT);
    // Repair a value that can't work: an old install may hold the 250 km the web page once
    // offered (clamped to 150) or even 0 (divides by zero in geo::projectToScreen).
    g_settings.rangeKm = repairRangeKm(p.getFloat("rangeKm", RANGE_KM_DEFAULT));
    // floor of 5: a stored 0 would boot with the panel dark forever, looking like a dead board
    g_brightnessDay    = constrain(p.getInt("bright", BRIGHTNESS_DEFAULT), 5, 255);
    g_volume           = p.getInt("vol", 60);
    g_muted            = p.getBool("mute", false);
    g_alertMode        = p.getInt("alertmode", 2);
    g_proximityKm      = p.getFloat("proxkm", 0.0f);
    g_useGps           = p.getBool("usegps", false);
    g_trailLen         = p.getInt("traillen", 2);
    g_maxAc            = p.getInt("maxac", 20);
    g_idleDimMs        = p.getUInt("idledim", IDLE_DIM_MS);
    g_fdSleep          = p.getBool("fdsleep", true);
    g_clockOn          = p.getBool("clock", true);
    g_units            = p.getInt("units", 1);   // DE: km, m, km/h unless chosen otherwise
    g_mapMode          = constrain(p.getInt("mapmode", 1), 0, 2);
    g_cartoKey         = p.getString("cartokey", "");
    g_quoteOn          = p.getBool("quote", true);
    g_overheadOn       = p.getBool("overhead", true);
    g_issOn            = p.getBool("iss", true);
    g_nightMode        = constrain(p.getInt("night", 1), 0, 3);
    g_quoteDone        = p.getLong("quoteday", 0);
    g_tempUnit         = p.getInt("tempu", 0);
    g_tz               = p.getString("tz", TZ_STR);
    g_bigText          = p.getBool("bigtext", false);
    p.end();
    // fonts are baked into the widgets at creation time, so the large-text flag must be
    // in place before display::begin() builds the UI (loadSettings runs first in setup)
    ui_set_large_text(g_bigText);
    radar::setLargeText(g_bigText);
}

// Audio alerts. g_alertMode: 0 = off, 1 = emergencies only, 2 = new aircraft + emergencies.
// g_proximityKm > 0 also pings (once) when any aircraft crosses into that radius.
static void checkAudioEvents() {
    if (!audio_present()) return;
    static std::set<std::string> seen, seenProx;
    static bool first = true;
    static uint32_t lastNew = 0;
    std::set<std::string> now, nowProx;
    for (const Aircraft &ac : g_snap) {
        const double d = geo::haversineKm(g_settings.homeLat, g_settings.homeLon, ac.lat, ac.lon);
        if (d > g_settings.rangeKm) continue;                 // in-range only
        const std::string hex = ac.hex.c_str();
        now.insert(hex);
        const bool isNew     = !first && !seen.count(hex);
        const bool emergency = acIsEmergency(ac.squawk) || ac.military;  // military: feed dbFlags

        // proximity: fire once, when an aircraft first crosses into the radius (any aircraft)
        if (g_proximityKm > 0.0f && d <= g_proximityKm) {
            nowProx.insert(hex);
            if (!first && !seenProx.count(hex)) audio_play(AUDIO_ALERT);
        }

        // new-in-range pings (on entry), gated by the alert mode
        if (isNew) {
            if (emergency) { if (g_alertMode >= 1) audio_play(AUDIO_ALERT); }   // emergencies only / +new
            else if (g_alertMode >= 2 && millis() - lastNew > 3000) {
                audio_play(AUDIO_NEW);                                          // new contact (rate-limited)
                lastNew = millis();
            }
        }
    }
    seen.swap(now);
    seenProx.swap(nowProx);
    first = false;
}

// Feed query radius: wider than the display range (so off-range traffic shows as edge
// arrows) AND wide enough to cover the proximity-alert circle (else an alert radius larger
// than the query would never fire), clamped to keep busy-airspace downloads bounded.
static float queryRadiusKm() {
    float km = g_settings.rangeKm * ADSB_QUERY_MULT;
    if (g_proximityKm > 0.0f && g_proximityKm * 1.2f > km) km = g_proximityKm * 1.2f;
    return constrain(km, ADSB_QUERY_MIN_KM, ADSB_QUERY_MAX_KM);
}

// The radar's centre: home, or -- while following an aircraft -- that aircraft.
static RadarSettings viewSettings() {
    RadarSettings s = g_settings;
    if (g_followHex.length()) { s.homeLat = g_followLat; s.homeLon = g_followLon; }
    return s;
}
// Ask adsb_task to re-query around the current centre (set before raising g_requery).
static void setQueryCenter() {
    const RadarSettings v = viewSettings();
    g_queryLat = v.homeLat;
    g_queryLon = v.homeLon;
}

// ---- Nachtmodus ----
static bool nightWindow(const struct tm &ti) {
    static const int win[4][2] = { {0, 0}, {22, 7}, {23, 6}, {21, 8} };   // start hour, end hour
    if (g_nightMode <= 0 || g_nightMode > 3) return false;
    const int h = ti.tm_hour, s = win[g_nightMode][0], e = win[g_nightMode][1];
    return s > e ? (h >= s || h < e) : (h >= s && h < e);
}
static void nightTick(const struct tm &ti) {       // once a second, with a valid clock
    const bool n = nightWindow(ti);
    if (n == g_night) return;
    g_night = n;
    audio_set_muted(g_muted || n);                 // quiet at night; the saved mute is unchanged
    Serial.printf("[night] %s\n", n ? "on" : "off");
}

// ---- "Gerade über dir" ----
static void fmtAltShort(char *b, size_t n, float ft) {
    if (g_units == 1) snprintf(b, n, "%.0f m", ft * 0.3048f);
    else              snprintf(b, n, "%.0f ft", ft);
}
static void overheadTick() {
    struct Seen { String hex; uint32_t ms; };
    static std::vector<Seen> recent;
    const uint32_t now = millis();
    for (size_t i = 0; i < recent.size();)          // forget planes notified long ago
        if (now - recent[i].ms > OVERHEAD_REPEAT_MS) recent.erase(recent.begin() + i); else ++i;
    if (!g_overheadOn || g_night || ui_message_up()) return;
    const Aircraft *best = nullptr;
    double bestD = OVERHEAD_KM;
    for (const Aircraft &a : g_snap) {
        if (a.onGround || a.altBaro != a.altBaro) continue;
        const double d = geo::haversineKm(g_settings.homeLat, g_settings.homeLon, a.lat, a.lon);
        if (d > bestD) continue;
        bool known = false;
        for (const Seen &s : recent) if (s.hex == a.hex) { known = true; break; }
        if (!known) { best = &a; bestD = d; }
    }
    if (!best) return;
    recent.push_back({best->hex, now});
    String call = best->flight; call.trim();
    if (!call.length()) call = best->hex;
    char alt[16]; fmtAltShort(alt, sizeof(alt), best->altBaro);
    char from[40] = "", to[40] = "", text[120];
    const bool haveRoute = route_get(call.c_str(), from, sizeof(from), to, sizeof(to)) && to[0];
    if (!haveRoute) route_request(call.c_str());   // so a tap on the notice shows the route soon
    snprintf(text, sizeof(text), "%s%s%s  \xC2\xB7  %s%s%s", call.c_str(), best->type.length() ? "  " : "",
             best->type.c_str(), alt, haveRoute ? "\nnach " : "", haveRoute ? to : "");
    ui_show_toast("Gerade \xC3\xBC" "ber dir", text, 15000, best->hex.c_str());
    Serial.printf("[overhead] %s %.1f km\n", call.c_str(), bestD);
}

// ---- Tagesrekorde (LittleFS /day.bin, damit ein Neustart sie nicht löscht) ----
struct DayRec {
    long  day = 0;                                  // YYYYMMDD
    int   count = 0;
    float maxAlt = -1, maxGs = -1, minDist = -1;
    char  altCall[10] = "", gsCall[10] = "", distCall[10] = "";
};
static DayRec g_day;
static std::vector<uint32_t> g_dayHex;              // sorted ICAO ids seen today (count = size)
static bool g_dayDirty = false;
static const char *DAY_FILE = "/day.bin";
static const size_t DAY_MAX_HEX = 4000;

static void dayLoad() {
    File f = LittleFS.open(DAY_FILE, "r");
    if (!f) return;
    DayRec r; uint32_t n = 0;
    if (f.read((uint8_t *)&r, sizeof(r)) == sizeof(r) && f.read((uint8_t *)&n, 4) == 4 && n <= DAY_MAX_HEX) {
        g_dayHex.resize(n);
        if (n == 0 || f.read((uint8_t *)g_dayHex.data(), n * 4) == n * 4) g_day = r;
        else g_dayHex.clear();
    }
    f.close();
}
static void daySave() {
    File f = LittleFS.open(DAY_FILE, "w");
    if (!f) return;
    const uint32_t n = g_dayHex.size();
    f.write((const uint8_t *)&g_day, sizeof(g_day));
    f.write((const uint8_t *)&n, 4);
    if (n) f.write((const uint8_t *)g_dayHex.data(), n * 4);
    f.close();
    g_dayDirty = false;
}
static void dayPublish() {
    ui_set_day_stats(g_day.count, g_day.maxAlt, g_day.altCall, g_day.maxGs, g_day.gsCall, g_day.minDist, g_day.distCall);
}
static void callOf(const Aircraft &a, char *b, size_t n) {
    String c = a.flight; c.trim();
    snprintf(b, n, "%s", c.length() ? c.c_str() : a.hex.c_str());
}
static void dayTick() {                             // each snapshot
    struct tm ti;
    if (!getLocalTime(&ti, 0) || ti.tm_year < 125) return;
    const long today = (long)(ti.tm_year + 1900) * 10000L + (ti.tm_mon + 1) * 100L + ti.tm_mday;
    if (g_day.day != today) { g_day = DayRec(); g_day.day = today; g_dayHex.clear(); g_dayDirty = true; }
    for (const Aircraft &a : g_snap) {
        const double d = geo::haversineKm(g_settings.homeLat, g_settings.homeLon, a.lat, a.lon);
        if (d > g_settings.rangeKm) continue;       // the circle around home, like the radar
        const uint32_t id = (uint32_t)strtoul(a.hex.c_str(), nullptr, 16);
        auto it = std::lower_bound(g_dayHex.begin(), g_dayHex.end(), id);
        if ((it == g_dayHex.end() || *it != id) && g_dayHex.size() < DAY_MAX_HEX) {
            g_dayHex.insert(it, id);
            g_day.count = (int)g_dayHex.size();
            g_dayDirty = true;
        }
        if (!a.onGround && a.altBaro == a.altBaro && a.altBaro > g_day.maxAlt) {
            g_day.maxAlt = a.altBaro; callOf(a, g_day.altCall, sizeof(g_day.altCall)); g_dayDirty = true;
        }
        if (a.gs == a.gs && a.gs > g_day.maxGs) {
            g_day.maxGs = a.gs; callOf(a, g_day.gsCall, sizeof(g_day.gsCall)); g_dayDirty = true;
        }
        if (!a.onGround && (g_day.minDist < 0 || d < g_day.minDist)) {
            g_day.minDist = (float)d; callOf(a, g_day.distCall, sizeof(g_day.distCall)); g_dayDirty = true;
        }
    }
    static uint32_t lastSave = 0;
    if (g_dayDirty && millis() - lastSave > 10UL * 60UL * 1000UL) { lastSave = millis(); daySave(); }
    dayPublish();
}

// ---- ISS: ein sichtbarer Überflug (Kern 0 holt die Position, Kern 1 zeigt den Hinweis) ----
// und die ISS-Seite: solange sie zu sehen ist, alle ISS_PAGE_POLL_MS eine frische Position
// (Tag und Nacht) und alle ISS_TRACK_MS die Bahn (20 min zurück bis 25 min voraus).
static volatile bool  g_issNew = false;             // core 0 -> core 1: a fresh, visible position
static volatile float g_issElev = 0, g_issBearing = 0;
static volatile bool  g_issPage = false;            // core 1 -> core 0: the ISS page is shown
static portMUX_TYPE   g_issMux = portMUX_INITIALIZER_UNLOCKED;
struct IssPos { double lat, lon; float alt, vel; bool sunlit, dark; };
static IssPos         g_issPos;                     // guarded by g_issMux
static volatile uint32_t g_issPosSeq = 0;
static float          g_issTrkLat[ISS_TRACK_POINTS], g_issTrkLon[ISS_TRACK_POINTS];   // g_issMux
static volatile int   g_issTrkN = 0;
static volatile uint32_t g_issTrkSeq = 0;

static void iss_fetch_track() {                      // core 0
    const time_t now = time(nullptr);
    char url[300];
    int n = snprintf(url, sizeof(url), "https://api.wheretheiss.at/v1/satellites/25544/positions?timestamps=");
    for (int i = 0; i < ISS_TRACK_POINTS; ++i)
        n += snprintf(url + n, sizeof(url) - n, "%s%ld", i ? "," : "",
                      (long)(now + (i * ISS_TRACK_STEP_S) - ISS_TRACK_PAST_S));
    uint8_t *buf = nullptr; size_t len = 0;
    if (!net_fetch_psram(url, ADSB_USER_AGENT, &buf, &len, 16384, 3500, 8000)) return;
    JsonDocument doc;
    const bool ok = !deserializeJson(doc, (const char *)buf, len);
    heap_caps_free(buf);
    if (!ok || !doc.is<JsonArray>()) return;
    float la[ISS_TRACK_POINTS], lo[ISS_TRACK_POINTS];
    int k = 0;
    for (JsonObject o : doc.as<JsonArray>()) {
        if (k >= ISS_TRACK_POINTS) break;
        if (!o["latitude"].is<double>()) continue;
        la[k] = o["latitude"].as<float>(); lo[k] = o["longitude"].as<float>(); ++k;
    }
    if (k < 2) return;
    portENTER_CRITICAL(&g_issMux);
    memcpy(g_issTrkLat, la, sizeof(float) * k);
    memcpy(g_issTrkLon, lo, sizeof(float) * k);
    g_issTrkN = k;
    portEXIT_CRITICAL(&g_issMux);
    g_issTrkSeq = g_issTrkSeq + 1;
}

static void iss_service() {                          // core 0 (adsb_task), WiFi up
    static uint32_t nextMs = 0, nextTrackMs = 0;
    static bool wasPage = false;
    const bool page = g_issPage;
    if (page && !wasPage) { nextMs = 0; nextTrackMs = 0; }   // page just opened: fetch now
    wasPage = page;
    if (!page && !g_issOn) return;
    const time_t now = time(nullptr);
    if (now < 1700000000L) return;                   // no clock yet
    if (page && (int32_t)(millis() - nextTrackMs) >= 0) {
        nextTrackMs = millis() + ISS_TRACK_MS;
        iss_fetch_track();
        return;                                       // one request per pass, be polite
    }
    if ((int32_t)(millis() - nextMs) < 0) return;
    nextMs = millis() + (page ? ISS_PAGE_POLL_MS : 90000UL);
    const bool dark = sky::sunElevationDeg(g_settings.homeLat, g_settings.homeLon, now) <= ISS_SUN_BELOW_DEG;
    if (!dark && !page) {
        nextMs = millis() + 5UL * 60UL * 1000UL;     // daylight: you could not see it anyway
        return;
    }
    uint8_t *buf = nullptr; size_t len = 0;
    if (!net_fetch_psram("https://api.wheretheiss.at/v1/satellites/25544", ADSB_USER_AGENT, &buf, &len, 8192, 3500, 6000))
        return;
    JsonDocument doc;
    const bool ok = !deserializeJson(doc, (const char *)buf, len);
    heap_caps_free(buf);
    if (!ok) return;
    const double lat = doc["latitude"] | 0.0, lon = doc["longitude"] | 0.0, alt = doc["altitude"] | 420.0;
    const double vel = doc["velocity"] | 27600.0;
    const bool sunlit = strcmp(doc["visibility"] | "", "daylight") == 0;   // the ISS itself in sunlight
    const double elev = sky::elevationDeg(g_settings.homeLat, g_settings.homeLon, lat, lon, alt);
    portENTER_CRITICAL(&g_issMux);
    g_issPos = { lat, lon, (float)alt, (float)vel, sunlit, dark };
    portEXIT_CRITICAL(&g_issMux);
    g_issPosSeq = g_issPosSeq + 1;
    if (!g_issOn || !dark) return;                   // the "ISS sichtbar!" hint: only after dark
    if (!page && elev > -15.0) nextMs = millis() + 20000UL;   // close: look again soon, a pass lasts minutes
    if (sunlit && elev >= ISS_MIN_ELEV_DEG) {
        g_issElev = (float)elev;
        g_issBearing = (float)sky::bearingDeg(g_settings.homeLat, g_settings.homeLon, lat, lon);
        g_issNew = true;
    }
}
static void issPageTick() {                          // core 1 (loop): feed the ISS page
    static uint32_t seenPos = 0, seenTrk = 0;
    g_issPage = ui_iss_view_active();
    if (seenPos != g_issPosSeq) {
        seenPos = g_issPosSeq;
        portENTER_CRITICAL(&g_issMux);
        const IssPos p = g_issPos;
        portEXIT_CRITICAL(&g_issMux);
        ui_set_iss_home(g_settings.homeLat, g_settings.homeLon);
        ui_set_iss(p.lat, p.lon, p.alt, p.vel, p.sunlit, p.dark);
    }
    if (seenTrk != g_issTrkSeq) {
        seenTrk = g_issTrkSeq;
        float la[ISS_TRACK_POINTS], lo[ISS_TRACK_POINTS];
        portENTER_CRITICAL(&g_issMux);
        const int n = g_issTrkN;
        memcpy(la, g_issTrkLat, sizeof(float) * n);
        memcpy(lo, g_issTrkLon, sizeof(float) * n);
        portEXIT_CRITICAL(&g_issMux);
        ui_set_iss_track(la, lo, n);
    }
}
static void issTick() {                              // core 1 (loop)
    static uint32_t lastToast = 0;
    if (!g_issNew) return;
    g_issNew = false;
    if (lastToast && millis() - lastToast < ISS_REPEAT_MS) return;
    lastToast = millis();
    char text[120];
    snprintf(text, sizeof(text), "Jetzt Richtung %s, %d\xC2\xB0 \xC3\xBC" "ber dem Horizont.\nEin heller Punkt, der ruhig \xC3\xBC" "ber den Himmel zieht.",
             sky::compassWord(g_issBearing), (int)lroundf(g_issElev));
    ui_show_toast("ISS sichtbar!", text, 30000, "");
    Serial.printf("[iss] visible: %.0f deg elevation, bearing %.0f\n", (double)g_issElev, (double)g_issBearing);
}

// ---- Amtliche Warnungen (DWD): ein Hinweis, sobald eine neue Warnung für den Standort gilt ----
static void warnTick() {                             // core 1
    static uint32_t seen[8] = {};
    static int seenN = 0;
    WeatherWarnings wn;
    if (!weather_warn_get(wn)) return;
    uint32_t now[3];
    for (int i = 0; i < wn.count; ++i) {
        const WeatherWarning &it = wn.items[i];
        uint32_t h = 2166136261u;                    // FNV-1a over event + level + onset
        for (const char *p = it.event; *p; ++p) h = (h ^ (uint8_t)*p) * 16777619u;
        h = (h ^ (uint32_t)it.level) * 16777619u;
        h = (h ^ (uint32_t)it.onset) * 16777619u;
        now[i] = h;
        bool known = false;
        for (int k = 0; k < seenN; ++k) known |= seen[k] == h;
        if (known || it.preliminary) continue;
        char text[120];
        time_t ex = (time_t)it.expires;
        struct tm te;
        if (it.expires > 0 && localtime_r(&ex, &te))
            snprintf(text, sizeof(text), "%s\ngilt bis %02d:%02d Uhr", it.headline, te.tm_hour, te.tm_min);
        else
            snprintf(text, sizeof(text), "%s", it.headline);
        ui_show_toast("Wetterwarnung (DWD)", text, 30000, "", weather_warn_color(it.level));
        Serial.printf("[dwd] new warning: %s\n", it.headline);
        break;                                       // one hint at a time; the page lists the rest
    }
    seenN = wn.count;
    for (int i = 0; i < wn.count; ++i) seen[i] = now[i];
}

// ---- Flugzeug verfolgen (das Auge auf der Detailkarte) ----
static const Aircraft *findAc(const String &hex) {
    for (const Aircraft &a : g_snap) if (a.hex == hex) return &a;
    return nullptr;
}
static void followReport() {
    const Aircraft *a = g_followHex.length() ? findAc(g_followHex) : nullptr;
    const float d = a ? (float)geo::haversineKm(g_settings.homeLat, g_settings.homeLon, a->lat, a->lon) : 0.0f;
    ui_set_following(g_followHex.c_str(), a ? a->flight.c_str() : "", d);
}
static void followRecentre(double lat, double lon) {
    g_followLat = lat;
    g_followLon = lon;
    g_requeryKm = queryRadiusKm();
    setQueryCenter();
    g_requery = true;                          // the feed follows too (else the plane leaves the query)
}
static void followCb(const char *hex) {        // from the UI: start (hex) or stop ("")
    if (hex && *hex) {
        const Aircraft *a = findAc(String(hex));
        if (!a) return;
        g_followHex = hex;
        g_followSeenMs = millis();
        followRecentre(a->lat, a->lon);
        Serial.printf("[follow] %s (%s)\n", hex, a->flight.c_str());
    } else {
        if (!g_followHex.length()) return;
        Serial.printf("[follow] stop %s\n", g_followHex.c_str());
        g_followHex = "";
        g_requeryKm = queryRadiusKm();
        setQueryCenter();                      // back home
        g_requery = true;
    }
    radar::update(g_snap, viewSettings());
    followReport();
    ui_on_data_updated();
}
// Each new snapshot: jump the centre to the plane once it has drifted far enough; give up
// after FOLLOW_LOST_MS without it in the feed.
static void followTick() {
    if (!g_followHex.length()) return;
    const Aircraft *a = findAc(g_followHex);
    if (a) {
        g_followSeenMs = millis();
        if (geo::haversineKm(g_followLat, g_followLon, a->lat, a->lon) > g_settings.rangeKm * FOLLOW_RECENTER_FRAC)
            followRecentre(a->lat, a->lon);
    } else if (millis() - g_followSeenMs > FOLLOW_LOST_MS) {
        Serial.printf("[follow] %s lost -> back home\n", g_followHex.c_str());
        g_followHex = "";
        g_requeryKm = queryRadiusKm();
        setQueryCenter();
        g_requery = true;
    }
    followReport();
}

// Double-tap zoom: change the display range, persist it, and ask adsb_task to
// re-query at a matching radius (safely, on its own core). Re-render immediately.
static void onRangeChange(float km) {
    g_settings.rangeKm = km;
    Preferences p;
    p.begin("capsuleradar", false);
    p.putFloat("rangeKm", km);
    p.end();
    g_requeryKm = queryRadiusKm();
    setQueryCenter();
    g_requery = true;
    radar::update(g_snap, viewSettings());   // instant visual zoom from the last snapshot
    ui_set_range_km(km);
    ui_on_data_updated();
}

// Persist the visual theme in NVS (called when the user holds the radar to switch it).
static void saveTheme(int t) {
    Preferences p;
    p.begin("capsuleradar", false);
    p.putInt("theme", t);
    p.end();
}

// Convert a UTC broken-down time to time_t (mktime assumes local TZ, so flip to UTC0).
static time_t utc_to_time(struct tm *utc) {
    setenv("TZ", "UTC0", 1); tzset();
    const time_t t = mktime(utc);
    setenv("TZ", g_tz.c_str(), 1); tzset();   // restore the SAVED zone, not the Spain default
    return t;
}

// Seed the ESP system clock from the RTC so the clock/date are right before NTP.
static void rtc_seed_clock() {
    struct tm utc;
    if (!rtc_read(&utc)) { Serial.println("[rtc] no valid time stored"); return; }
    const time_t t = utc_to_time(&utc);
    struct timeval tv = { t, 0 };
    settimeofday(&tv, nullptr);
    Serial.println("[rtc] system clock seeded from RTC");
}

// Brightness: face-down sleep wins (screen off), then the idle clock, then the idle dim.
// The clock ramps the panel from the day brightness to clockB along with its animation,
// so the loop calls this on every pass; the panel is written only when the value changes.
static bool g_asleep    = false;   // face-down
static bool g_idle      = false;   // no touch for a while
static bool g_clockHold = false;   // idle with the clock on, but an emergency in range keeps the radar up
// ---- Akku-Sparmodus: nur ohne USB-Strom ----
// Am Netzteil läuft alles wie immer. Im Akkubetrieb: WLAN-Modem-Schlaf (der größte Posten:
// das Funkteil wacht nur noch zu den Beacons auf), Prozessor auf BATT_CPU_MHZ, und nach der
// eingestellten Zeit ohne Berührung geht der Bildschirm aus (Tippen weckt ihn); solange er
// dunkel ist, ruhen Sweep und Neuzeichnen und der Prozessor läuft mit BATT_DARK_CPU_MHZ.
// Eine Notfall-Squawk in der Nähe hält den Bildschirm an (wie beim Uhr-Ruhezustand).
static void powerTick() {
    static const uint32_t OFF_MS[5] = { 0, 300000UL, 600000UL, 900000UL, 1800000UL };   // Nie/5/10/15/30 min
    const uint32_t offMs = OFF_MS[constrain(g_battOff, 0, 4)];
    g_battDark = g_onBattery && offMs && display::inactiveMs() > offMs && !g_clockHold;
    const int mode = !g_onBattery ? 0 : ((g_battDark || g_asleep) ? 2 : 1);
    static int shown = -1;
    if (mode == shown) return;
    shown = mode;
    if (WiFi.getMode() != WIFI_OFF) WiFi.setSleep(mode != 0);
    setCpuFrequencyMhz(mode == 0 ? 240 : (mode == 1 ? BATT_CPU_MHZ : BATT_DARK_CPU_MHZ));
    display::setPowerSave(mode == 2);
    Serial.printf("[power] %s (CPU %u MHz)\n", mode == 0 ? "mains" : (mode == 1 ? "battery" : "battery, screen off"),
                  (unsigned)getCpuFrequencyMhz());
}

static void applyBrightness() {
    const int day = g_brightnessDay;
    int b = day;
    // p is 0 on the pass that starts the clock (and a full LVGL repaint follows it), so test
    // clockRequested() too: falling through to the idle dim there would blink the panel.
    const float p = radar::clockProgress();
    if (radar::clockRequested() || p > 0) {
        const int clockB = max(day * CLOCK_BRIGHTNESS_PCT / 100, min(day, BRIGHTNESS_IDLE));
        b = day + (int)lroundf((float)(clockB - day) * p);
    } else if (g_idle && !g_clockHold) {
        b = min(day, BRIGHTNESS_IDLE);                           // idle only dims down
    }
    if (g_night && display::inactiveMs() > NIGHT_WAKE_MS)        // night mode: nearly dark;
        b = min(b, NIGHT_BRIGHTNESS);                            // a touch lights it up again
    if (g_asleep || g_battDark) b = 0;                           // face-down / battery saver -> off
    static int shown = -1;
    if (b != shown) { shown = b; display::setBrightness((uint8_t)b); }
}

// ----------------------------- configuration web --------------------------------
static WebServer g_web(80);

// ---- cross-site request guard (CSRF) ----
// A hostile web page can make the VICTIM's browser send requests to this device, which
// sits on the same LAN. It cannot read any answer (we send no CORS headers), so refusing
// the request defeats it. Two layers:
//  - requestCrossSite() refuses what the browser itself marks as cross-site. Over plain
//    http:// browsers send NO Sec-Fetch-Site (Fetch Metadata only goes to HTTPS and
//    localhost), but every cross-site POST carries Origin. That guards the POSTs (/save,
//    /wifi, /poweroff, /update): plain HTML forms send those, so they cannot carry a
//    custom header. Same-origin requests and header-less clients (curl, the IDE's
//    uploader) pass.
//  - refuseUnlessPageFetch() guards the live-setting GETs (/bright, /vol, ...) as well. A
//    cross-site <img src="http://capsuleradar.local/bright?v=5"> sends neither
//    Sec-Fetch-Site nor Origin, so these also demand the WEB_PAGE_HDR header. Only a script
//    can add a custom header, and a cross-origin fetch() with one needs a CORS preflight
//    this server never approves; <img>, links and forms cannot send it at all. The config
//    page's own fetch() calls (G() in its script) send it; curl needs -H 'X-Radar: 1'.
#define WEB_PAGE_HDR "X-Radar"
#define WEB_STR_(x) #x
#define WEB_STR(x) WEB_STR_(x)        // a number macro (SCREEN_W) as a string literal
static bool requestCrossSite() {
    const String sfs = g_web.header("Sec-Fetch-Site");
    if (sfs.length() && sfs != "same-origin" && sfs != "none") return true;
    const String origin = g_web.header("Origin");
    if (origin.length()) {
        // "http://192.168.4.1" / "https://capsuleradar.local": compare the authority
        // with the Host header, ignoring default ports on either side.
        const int scheme = origin.indexOf("://");
        String auth = (scheme < 0) ? origin : origin.substring(scheme + 3);
        const int slash = auth.indexOf('/');
        if (slash >= 0) auth = auth.substring(0, slash);
        String host = g_web.hostHeader();
        if (auth.endsWith(":80"))  auth = auth.substring(0, auth.length() - 3);
        if (auth.endsWith(":443")) auth = auth.substring(0, auth.length() - 4);
        if (host.endsWith(":80"))  host = host.substring(0, host.length() - 3);
        if (host.endsWith(":443")) host = host.substring(0, host.length() - 4);
        if (!auth.equalsIgnoreCase(host)) return true;
    }
    return false;
}

// First line of every state-changing POST handler: rejects (and answers 403) or passes.
static bool refuseIfCrossSite() {
    if (!requestCrossSite()) return false;
    g_web.send(403, "text/plain", "cross-site request rejected");
    return true;
}

// First line of every live-setting GET handler (see the guard notes above).
static bool refuseUnlessPageFetch() {
    if (g_web.header(WEB_PAGE_HDR) != "1") {
        g_web.send(403, "text/plain", "missing " WEB_PAGE_HDR " header");
        return true;
    }
    return refuseIfCrossSite();
}

// A buzzer has no level (BOARD_HAS_BUZZER ignores the volume), so its page has no slider.
#if BOARD_HAS_BUZZER
#define VOL_HIDE " hidden"
#else
#define VOL_HIDE ""
#endif

// Escape a value for an HTML attribute in single quotes.
static String htmlAttr(const String &s) {
    String o;
    for (size_t i = 0; i < s.length(); ++i) {
        const char c = s[i];
        if (c == '\'') o += "&#39;"; else if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else o += c;
    }
    return o;
}

static void handleRoot() {
    const int th = radar::theme();
    // The page's own list (WEB_RANGE_KM, config.h) ends at 150 km: it once offered 250,
    // which the feed query clamps to ADSB_QUERY_MAX_KM — the outer rings stayed empty.
    // The value submitted stays in km (the device works in km); only the label is shown in
    // the user's chosen distance unit so the config page matches the screen. A stored
    // range that isn't in the list (20 km from the zoom button) gets its own entry with its
    // exact value, so saving the form with the other fields leaves the range alone.
    const float    ufac  = (g_units == 0) ? 0.539957f : (g_units == 2 ? 0.621371f : 1.0f);
    const char    *uname = (g_units == 0) ? "nm" : (g_units == 2 ? "mi" : "km");
    String ropts;
    bool   rlisted = false;
    for (float rkm : WEB_RANGE_KM) {
        const bool sel = fabsf(rkm - g_settings.rangeKm) < 0.05f;
        if (sel) rlisted = true;
        char o[72];
        snprintf(o, sizeof(o), "<option value=%d%s>%.0f %s</option>",
                 (int)(rkm + 0.5f), sel ? " selected" : "", rkm * ufac, uname);
        ropts += o;
    }
    if (!rlisted) {
        char o[80];
        snprintf(o, sizeof(o), "<option value=%.2f selected>%.0f %s</option>",
                 g_settings.rangeKm, g_settings.rangeKm * ufac, uname);
        ropts += o;
    }
    const char *tnames[] = {"Phosphor", "Orb", "Amber CRT", "Military"};
    String topts;
    for (int i = 0; i < 4; ++i) {
        char o[80];
        snprintf(o, sizeof(o), "<option value=%d%s>%s</option>", i, i == th ? " selected" : "", tnames[i]);
        topts += o;
    }
    const int idleSecs[] = {10, 20, 30, 60, 120, 300, 1800, 3600, 7200, 14400, 28800};
    const int curIdle = (int)(g_idleDimMs / 1000);
    String iopts;
    for (int sV : idleSecs) {
        char lbl[16];
        if      (sV < 60)   snprintf(lbl, sizeof(lbl), "%d s", sV);
        else if (sV < 3600) snprintf(lbl, sizeof(lbl), "%d min", sV / 60);
        else                snprintf(lbl, sizeof(lbl), "%d h", sV / 3600);
        char o[96];
        snprintf(o, sizeof(o), "<option value=%d%s>%s</option>", sV, sV == curIdle ? " selected" : "", lbl);
        iopts += o;
    }
    { char o[64]; snprintf(o, sizeof(o), "<option value=0%s>Nie</option>", curIdle == 0 ? " selected" : ""); iopts += o; }
    const char *unames[] = {"Luftfahrt (ft, kt, nm, \xC2\xB0" "C)", "Metrisch (m, km/h, km, \xC2\xB0" "C)", "Imperial (ft, mph, mi, \xC2\xB0" "F)"};
    String uopts;
    for (int i = 0; i < 3; ++i) {
        char o[96];
        snprintf(o, sizeof(o), "<option value=%d%s>%s</option>", i, i == g_units ? " selected" : "", unames[i]);
        uopts += o;
    }
    const char *tunames[] = {"Wie Einheiten", "\xC2\xB0" "C", "\xC2\xB0" "F"};
    String tuopts;
    for (int i = 0; i < 3; ++i) {
        char o[64];
        snprintf(o, sizeof(o), "<option value=%d%s>%s</option>", i, i == g_tempUnit ? " selected" : "", tunames[i]);
        tuopts += o;
    }
    const char *tlnames[] = {"Aus", "Kurz", "Mittel", "Lang"};
    String tlopts;
    for (int i = 0; i < 4; ++i) {
        char o[64];
        snprintf(o, sizeof(o), "<option value=%d%s>%s</option>", i, i == g_trailLen ? " selected" : "", tlnames[i]);
        tlopts += o;
    }
    const int mxvals[] = {10, 15, 20, 30, 40, 60};   // max aircraft on the scope (<= feed cap)
    String mxopts;
    for (int mv : mxvals) {
        char o[64];
        snprintf(o, sizeof(o), "<option value=%d%s>%d</option>", mv, mv == g_maxAc ? " selected" : "", mv);
        mxopts += o;
    }
    // minimum-altitude filter options (stored in ft; labels show ft + km for clarity)
    const struct { int ft; const char *lbl; } mavals[] = {
        {0, "Aus"}, {5000, "&gt; 5.000 ft (1,5 km)"}, {10000, "&gt; 10.000 ft (3 km)"},
        {20000, "&gt; 20.000 ft (6 km)"}, {33000, "&gt; 33.000 ft (10 km)"},
    };
    String maopts;
    for (auto &mv : mavals) {
        char o[96];
        snprintf(o, sizeof(o), "<option value=%d%s>%s</option>", mv.ft, mv.ft == g_minAltFt ? " selected" : "", mv.lbl);
        maopts += o;
    }
    // maximum-altitude filter (heli / low-traffic spotting): same steps, "below" phrasing
    const struct { int ft; const char *lbl; } mbvals[] = {
        {0, "Aus"}, {5000, "&lt; 5.000 ft (1,5 km)"}, {10000, "&lt; 10.000 ft (3 km)"},
        {20000, "&lt; 20.000 ft (6 km)"},
    };
    String mbopts;
    for (auto &mv : mbvals) {
        char o[96];
        snprintf(o, sizeof(o), "<option value=%d%s>%s</option>", mv.ft, mv.ft == g_maxAltFt ? " selected" : "", mv.lbl);
        mbopts += o;
    }
    const char *anames[] = {"Aus", "Nur Notfälle", "Neue Flugzeuge + Notfälle"};
    String aopts;
    for (int i = 0; i < 3; ++i) {
        char o[80];
        snprintf(o, sizeof(o), "<option value=%d%s>%s</option>", i, i == g_alertMode ? " selected" : "", anames[i]);
        aopts += o;
    }
    const int proxUnit[] = {0, 2, 5, 10, 25};   // 0 = off; rest in the user's distance unit
    String popts;
    for (int pv : proxUnit) {
        const float pkm = (pv == 0) ? 0.0f : (pv / ufac);   // user unit -> km (value submitted)
        const bool  sel = (pv == 0) ? (g_proximityKm <= 0.0f) : (fabsf(g_proximityKm - pkm) < 0.4f);
        char lbl[24];
        if (pv == 0) snprintf(lbl, sizeof(lbl), "Aus");
        else         snprintf(lbl, sizeof(lbl), "%d %s", pv, uname);
        char o[80];
        snprintf(o, sizeof(o), "<option value=%.3f%s>%s</option>", pkm, sel ? " selected" : "", lbl);
        popts += o;
    }
    String tzopts;   // time-zone dropdown (value = index into TZOPTS; mapped to POSIX TZ on save)
    for (int i = 0; i < TZOPTS_N; ++i) {
        char o[128];
        snprintf(o, sizeof(o), "<option value=%d data-off=%d data-dst=%d%s>%s</option>",
                 i, TZOPTS[i].offMin, TZOPTS[i].dst, g_tz == TZOPTS[i].tz ? " selected" : "", TZOPTS[i].label);
        tzopts += o;
    }
    String gpsRow;   // only on the -G variant: offer to auto-set the centre from GPS
    if (gps_present()) {
        gpsRow  = "<label><input type=checkbox class=ck ";
        gpsRow += g_useGps ? "checked" : "";
        gpsRow += " onchange='gp(this.checked)'>GPS für den Standort verwenden</label>";
        gpsRow += "<div style='font-size:12px;opacity:.6;margin:-2px 0 6px'>"
                  "Wenn aktiv, gilt der Standort oben, bis das GPS einen Fix hat &ndash; danach übernimmt das GPS.</div>";
    }
    // 16 KB: the page outgrew 10 KB (~10.3 KB with the GPS row), and snprintf silently cut
    // off the closing </script>, so none of the live-setting handlers existed in the browser.
    static const size_t BUFSZ = 28672;   // DE: German labels + the photo card
    static char *buf = (char *)ps_malloc(BUFSZ);   // PSRAM: keep this big page buffer off the scarce
    if (!buf) return;                              //   internal heap (the contiguous RAM mbedTLS needs)
    const int len = snprintf(buf, BUFSZ,
        "<!DOCTYPE html><html lang=de><head><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>" UI_APP_NAME "</title>"
        "<link rel=stylesheet href='https://unpkg.com/leaflet@1.9.4/dist/leaflet.css'>"
        "<script src='https://unpkg.com/leaflet@1.9.4/dist/leaflet.js'></script>"
        "<style>"
        "*{box-sizing:border-box}"
        "body{background:radial-gradient(circle at 50%% -10%%,#0a1f15,#04100a 70%%);color:#cdd6d1;"
        "font-family:system-ui,-apple-system,sans-serif;margin:0 auto;padding:20px;max-width:480px;min-height:100vh}"
        ".hd{display:flex;align-items:center;gap:12px;margin-bottom:16px}"
        ".dot{width:44px;height:44px;border-radius:50%%;border:2px solid #1dff86;position:relative;"
        "overflow:hidden;flex:0 0 auto;box-shadow:0 0 16px rgba(29,255,134,.4)}"
        ".dot::before{content:'';position:absolute;inset:0;animation:sw 3s linear infinite;"
        "background:conic-gradient(from 0deg,rgba(29,255,134,.65),transparent 55%%)}"
        "@keyframes sw{to{transform:rotate(360deg)}}"
        "h1{color:#1dff86;font-size:20px;margin:0}.sub{color:#6f8c7d;font-size:12px;margin:2px 0 0}"
        ".t{color:#1dff86;font-size:11px;letter-spacing:1.5px;text-transform:uppercase;margin-bottom:10px;opacity:.85}"
        "label{display:block;margin:12px 0 4px;color:#9affc8;font-size:13px}"
        "input,select{width:100%%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #2a4a39;"
        "background:#0c1a12;color:#eafff3;font-size:16px}"
        "input:focus,select:focus{outline:none;border-color:#1dff86;box-shadow:0 0 0 2px rgba(29,255,134,.18)}"
        "button{margin-top:16px;width:100%%;padding:12px;border:0;border-radius:8px;background:#1dff86;"
        "color:#04140b;font-weight:700;font-size:16px}button:active{opacity:.85}"
        ".w{background:#ffb23c}.card{background:rgba(10,20,14,.85);border:1px solid #1f3a2b;border-radius:14px;padding:16px;margin-bottom:14px}"
        ".ft{color:#5f7a6c;font-size:12px;text-align:center;margin-top:6px}.ft code{color:#9affc8}"
        ".ck{width:auto;display:inline;margin-right:8px;vertical-align:middle}"
        ".sec{background:#0c1a12!important;color:#1dff86!important;border:1px solid #2a4a39!important}"
        "#map{height:220px;border-radius:10px;margin:6px 0 8px;border:1px solid #2a4a39;z-index:0}"
        "</style></head><body>"
        "<div class=hd><div class=dot></div><div><h1>" UI_APP_NAME "</h1><p class=sub>Einstellungen &middot; basiert auf Capsule Radar</p></div></div>"
        "<div class=card><div class=t>Standort &amp; Reichweite</div><form method=POST action=/save>"
        "<label>Mittelpunkt &mdash; auf die Karte tippen oder die Nadel ziehen</label>"
        "<div id=map></div>"
        "<label>Breitengrad (Mitte)</label><input id=lat name=lat value='%.5f'>"
        "<label>Längengrad (Mitte)</label><input id=lon name=lon value='%.5f'>"
        "%s"
        "<label>Anzeigebereich</label><select name=range>%s</select>"
        "<label>Design</label><select name=theme>%s</select>"
        "<label>Zeitzone</label><select name=tz>%s</select>"
        "<label>Dunkle CARTO-Karte: Schlüssel (optional)</label><input name=ckey value='%s' autocomplete=off "
        "placeholder='leer = OpenStreetMap-Karte'>"
        "<div style='font-size:12px;opacity:.6;margin:2px 0 6px'>Kostenlos für private Nutzung: "
        "<a href='https://carto.com/basemaps/apikey' target=_blank style='color:#9affc8'>carto.com/basemaps/apikey</a>. "
        "Ohne Schlüssel zeigt das Radar die OpenStreetMap-Karte.</div>"
        "<button>Speichern &amp; neu starten</button></form></div>"
        "<div class=card><div class=t>Anzeige</div>"
        "<label>Helligkeit</label>"
        "<input type=range min=5 max=255 value='%d' oninput='b(this.value,0)' onchange='b(this.value,1)'>"
        "<label>Uhr oder Abdunkeln nach</label><select onchange='d(this.value)'>%s</select>"
        "<label><input type=checkbox class=ck %s onchange='cl(this.checked)'>Uhr statt Abdunkeln anzeigen</label>"
        "<label><input type=checkbox class=ck %s onchange='fd(this.checked)'>Bildschirm aus, wenn mit dem Display nach unten abgelegt</label>"
        "<label><input type=checkbox class=ck %s onchange='sw(this.checked)'>Radar-Sweep anzeigen</label>"
        "<label><input type=checkbox class=ck %s onchange='ap(this.checked)'>Flughäfen anzeigen</label>"
        "<label><input type=checkbox class=ck %s onchange='hg(this.checked)'>Flugzeuge am Boden ausblenden</label>"
        "<label>Mindesthöhe</label><select onchange='ma(this.value)'>%s</select>"
        "<label>Maximalhöhe</label><select onchange='mb(this.value)'>%s</select>"
        "<label><input type=checkbox class=ck %s onchange='mo(this.checked)'>Nur Militärflugzeuge</label>"
        "<label>Flugspuren</label><select onchange='tl(this.value)'>%s</select>"
        "<label>Max. Flugzeuge auf dem Bildschirm</label><select onchange='mx(this.value)'>%s</select>"
        "<label><input type=checkbox class=ck %s onchange='bt(this.checked)'>Große Schrift (startet das Gerät neu)</label>"
        "<label>Bildschirmdrehung (Grad im Uhrzeigersinn)</label>"
        "<input type=number min=0 max=359 step=1 value='%d' onchange='ro(this.value)'>"
        "<label>Einheiten</label><select onchange='u(this.value)'>%s</select>"
        "<label>Temperatur (Wetter)</label><select onchange='tu(this.value)'>%s</select></div>"
        "<div class=card><div class=t>Ton</div>"
        "<div" VOL_HIDE "><label>Lautstärke</label>"
        "<input type=range min=0 max=100 value='%d' oninput='v(this.value,0)' onchange='v(this.value,1)'></div>"
        "<label><input type=checkbox class=ck %s onchange='m(this.checked)'>Hinweistöne stumm</label>"
        "<label>Hinweiston bei</label><select onchange='al(this.value)'>%s</select>"
        "<label>Annäherungsalarm</label><select onchange='px(this.value)'>%s</select>"
        "<button type=button class=sec onclick='t()'>Ton testen</button></div>"
        "<div class=card><div class=t>Netzwerk</div>"
        "<p style='color:#9affc8;font-size:13px;margin:0 0 4px'>Gespeichertes WLAN vergessen und das Einrichtungsportal wieder öffnen.</p>"
        "<form method=POST action=/wifi><button class=w>WLAN zurücksetzen</button></form></div>"
        "<div class=card><div class=t>Foto</div>"
        "<p style='color:#9affc8;font-size:13px;margin:0 0 8px'>Erscheint am Gerät zwei Seiten links vom Radar. "
        "Es wird nur auf dem Gerät gespeichert.</p>"
        "<img id=pv src='/photo.jpg' alt='' style='display:block;width:100%%;max-width:220px;aspect-ratio:1;object-fit:cover;"
        "border-radius:50%%;margin:0 auto 8px' onerror=\"this.style.display='none'\">"
        "<input type=file id=pf accept='image/*'>"
        "<button type=button onclick='up()'>Foto hochladen</button>"
        "<button type=button class=sec onclick='pd()'>Foto löschen</button>"
        "<div id=pm style='color:#9affc8;font-size:13px;margin-top:8px'></div></div>"
        "<p class=ft>Erreichbar unter <code>" DEVICE_HOSTNAME ".local</code> &middot; <a href=/update style='color:#9affc8'>Firmware-Update</a> &middot; v" FW_VERSION "</p>"
        "<script>"
        "var C=[%.5f,%.5f];var MAP=L.map('map').setView(C,10);"
        "L.tileLayer('https://tile.openstreetmap.org/{z}/{x}/{y}.png',{maxZoom:19,attribution:'(c) OpenStreetMap'}).addTo(MAP);"
        "var MK=L.marker(C,{draggable:true}).addTo(MAP);"
        "function S(p){document.getElementById('lat').value=p.lat.toFixed(5);document.getElementById('lon').value=p.lng.toFixed(5);}"
        "MK.on('dragend',function(){S(MK.getLatLng());});"
        "MAP.on('click',function(e){MK.setLatLng(e.latlng);S(e.latlng);});"
        "setTimeout(function(){MAP.invalidateSize();},300);"
        "function G(p){fetch(p,{headers:{'" WEB_PAGE_HDR "':'1'}})}"
        "function b(v,s){G('/bright?v='+v+(s?'&save=1':''))}"
        "function v(x,s){G('/vol?v='+x+(s?'&save=1':''))}"
        "function m(c){G('/vol?mute='+(c?1:0)+'&save=1')}"
        "function t(){G('/vol?test=1')}"
        "function d(v){G('/idle?v='+v+'&save=1')}"
        "function fd(c){G('/fdsleep?v='+(c?1:0)+'&save=1')}"
        "function sw(c){G('/sweep?v='+(c?1:0)+'&save=1')}"
        "function ap(c){G('/airports?v='+(c?1:0)+'&save=1')}"
        "function hg(c){G('/ground?v='+(c?1:0)+'&save=1')}"
        "function ma(v){G('/altmin?v='+v+'&save=1')}"
        "function mb(v){G('/altmax?v='+v+'&save=1')}"
        "function mo(c){G('/milonly?v='+(c?1:0)+'&save=1')}"
        "function tl(v){G('/trail?v='+v+'&save=1')}"
        "function mx(v){G('/maxac?v='+v+'&save=1')}"
        "function bt(c){G('/bigtext?v='+(c?1:0)+'&save=1')}"
        "function ro(v){G('/rotate?v='+v+'&save=1')}"
        "function u(v){G('/units?v='+v+'&save=1')}"
        "function tu(v){G('/tempu?v='+v+'&save=1')}"
        "function al(v){G('/alerts?mode='+v+'&save=1')}"
        "function px(v){G('/alerts?prox='+v+'&save=1')}"
        "function gp(c){G('/gps?v='+(c?1:0)+'&save=1')}"
        "function cl(c){G('/clock?v='+(c?1:0)+'&save=1')}"
        // own photo: crop to the screen size in the browser (fills the round screen), upload as JPEG
        "function up(){var f=document.getElementById('pf').files[0],m=document.getElementById('pm');"
        "if(!f){m.textContent='Bitte zuerst ein Foto auswählen.';return}m.textContent='Wird vorbereitet...';"
        "var i=new Image();i.onload=function(){var W=" WEB_STR(SCREEN_W) ",H=" WEB_STR(SCREEN_H) ","
        "c=document.createElement('canvas');c.width=W;c.height=H;var x=c.getContext('2d'),"
        "s=Math.max(W/i.width,H/i.height),w=i.width*s,h=i.height*s;x.fillStyle='#000';x.fillRect(0,0,W,H);"
        "x.drawImage(i,(W-w)/2,(H-h)/2,w,h);c.toBlob(function(b){var d=new FormData();d.append('f',b,'photo.jpg');"
        "m.textContent='Wird hochgeladen...';fetch('/photo',{method:'POST',body:d,headers:{'" WEB_PAGE_HDR "':'1'}})"
        ".then(function(r){return r.text()}).then(function(t){m.textContent=t;var v=document.getElementById('pv');"
        "v.style.display='block';v.src='/photo.jpg?'+Date.now()}).catch(function(){m.textContent='Hochladen fehlgeschlagen'})},"
        "'image/jpeg',0.88)};i.onerror=function(){m.textContent='Dieses Bild kann der Browser nicht öffnen.'};"
        "i.src=URL.createObjectURL(f)}"
        "function pd(){fetch('/photodel',{method:'POST',headers:{'" WEB_PAGE_HDR "':'1'}}).then(function(r){return r.text()})"
        ".then(function(t){document.getElementById('pv').style.display='none';document.getElementById('pm').textContent=t})}"
        // auto-pick the visitor's time zone from their browser clock (only if they haven't set one)
        "var TZSET=%d;(function(){if(TZSET)return;"
        "var d=new Date(),j=new Date(d.getFullYear(),0,1).getTimezoneOffset(),"
        "u=new Date(d.getFullYear(),6,1).getTimezoneOffset(),o=-Math.max(j,u),s=(j!=u)?1:0,"
        "e=document.querySelector('select[name=tz]'),b=-1,i;"
        "for(i=0;i<e.options.length;i++){if(+e.options[i].dataset.off===o&&+e.options[i].dataset.dst===s){b=i;break;}}"
        "if(b<0)for(i=0;i<e.options.length;i++){if(+e.options[i].dataset.off===o){b=i;break;}}"
        "if(b>=0)e.selectedIndex=b;})();</script></body></html>",
        g_settings.homeLat, g_settings.homeLon, gpsRow.c_str(), ropts.c_str(), topts.c_str(),
        tzopts.c_str(), htmlAttr(g_cartoKey).c_str(),
        g_brightnessDay, iopts.c_str(), g_clockOn ? "checked" : "", g_fdSleep ? "checked" : "", g_showSweep ? "checked" : "",
        g_showAirports ? "checked" : "", g_hideGround ? "checked" : "", maopts.c_str(), mbopts.c_str(), g_milOnly ? "checked" : "",
        tlopts.c_str(), mxopts.c_str(), g_bigText ? "checked" : "", g_rotation, uopts.c_str(), tuopts.c_str(),
        g_volume, g_muted ? "checked" : "", aopts.c_str(), popts.c_str(),
        g_settings.homeLat, g_settings.homeLon, (g_tz == TZ_STR ? 0 : 1));
    if (len >= (int)BUFSZ)   // truncated page = broken <script>; make it loud, not silent
        Serial.printf("[web] config page truncated: %d bytes > %u buffer\n", len, (unsigned)BUFSZ);
    g_web.send(200, "text/html", buf);
}

// Nothing saved and no restart when an input is invalid: the browser shows this short
// error page instead of the device rebooting centred on (0,0).
static void sendSaveError(const char *field) {
    String body = "<meta charset=utf-8><body style='background:#06100a;color:#ffb23c;font-family:sans-serif;padding:24px'>"
                  "Nicht gespeichert: <b>";
    body += field;
    body += "</b> muss eine Zahl sein, z.&nbsp;B. 38.8409 (Punkt oder Komma). "
            "<a href='/' style='color:#1dff86'>Zurück zu den Einstellungen</a></body>";
    g_web.send(400, "text/html", body);
}

static void handleSave() {
    if (refuseIfCrossSite()) return;
    // Validate EVERYTHING first, write only if all fields pass. String::toDouble() used
    // to accept "" (0) and "38,84" (38) — both inside the valid range, both saved.
    double lat = 0.0, lon = 0.0, range = 0.0;
    if (g_web.hasArg("lat")) {
        if (!parseDoubleStrict(g_web.arg("lat").c_str(), &lat)) return sendSaveError("Breitengrad");
        if (lat < -90.0 || lat > 90.0)          return sendSaveError("Breitengrad (-90..90)");
    }
    if (g_web.hasArg("lon")) {
        if (!parseDoubleStrict(g_web.arg("lon").c_str(), &lon)) return sendSaveError("Längengrad");
        if (lon < -180.0 || lon > 180.0)        return sendSaveError("Längengrad (-180..180)");
    }
    if (g_web.hasArg("range")) {
        if (!parseDoubleStrict(g_web.arg("range").c_str(), &range)) return sendSaveError("Anzeigebereich");
    }
    const int tzIdx = g_web.hasArg("tz") ? g_web.arg("tz").toInt() : -1;

    Preferences p;
    p.begin("capsuleradar", false);
    if (g_web.hasArg("lat"))   p.putDouble("homeLat", lat);
    if (g_web.hasArg("lon"))   p.putDouble("homeLon", lon);
    // range: repaired, not snapped — never 0 (divides by zero in geo::projectToScreen)
    if (g_web.hasArg("range")) p.putFloat("rangeKm", repairRangeKm((float)range));
    if (g_web.hasArg("theme")) p.putInt("theme", g_web.arg("theme").toInt());
    if (tzIdx >= 0 && tzIdx < TZOPTS_N) p.putString("tz", TZOPTS[tzIdx].tz);
    if (g_web.hasArg("ckey")) {   // CARTO key: letters, digits, - and _ only (it goes into a URL)
        String k = g_web.arg("ckey");
        k.trim();
        String clean;
        for (size_t i = 0; i < k.length() && clean.length() < 72; ++i) {
            const char ch = k[i];
            if (isalnum((unsigned char)ch) || ch == '-' || ch == '_' || ch == '.') clean += ch;
        }
        p.putString("cartokey", clean);
    }
    p.end();
    g_web.send(200, "text/html",
        "<meta charset=utf-8><meta http-equiv=refresh content='4;url=/'><body style='background:#06100a;color:#1dff86;"
        "font-family:sans-serif;padding:24px'>Gespeichert. Neustart&hellip;</body>");
    delay(400);
    ESP.restart();
}

static void handleWifi() {
    if (refuseIfCrossSite()) return;
    g_web.send(200, "text/html",
        "<meta charset=utf-8><body style='background:#06100a;color:#ffb23c;font-family:sans-serif;padding:24px'>"
        "WLAN zurückgesetzt. Mit dem Netzwerk <b>" SETUP_AP_NAME "</b> verbinden, um es neu einzurichten.</body>");
    delay(400);                     // let the response reach the browser
    // The driver stores the saved AP in its own NVS namespace ("nvs.net80211"). On Arduino
    // core 3.x both wm.resetSettings() and WiFi.disconnect(true,true) can silently no-op
    // (they fail once the driver is off), so v1.3.19's reset still reconnected. Erasing that
    // namespace directly is unconditional — it works whatever state the WiFi driver is in.
    g_wm.resetSettings();           // best-effort driver-level erase first...
    WiFi.disconnect(false, true);   // ...keep WiFi up so the erase can actually run
    delay(100);
    nvs_handle_t h;                 // ...then the guaranteed path: wipe the driver's namespace
    if (nvs_open("nvs.net80211", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    delay(300);                     // let NVS finish committing before the reboot
    ESP.restart();
}

static void handleBright() {
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_brightnessDay = constrain((int)g_web.arg("v").toInt(), 5, 255);  // floor 5: 0 looks like a dead board
        applyBrightness();
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putInt("bright", g_brightnessDay);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleVol() {
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v"))    { g_volume = constrain((int)g_web.arg("v").toInt(), 0, 100); audio_set_volume(g_volume); }
    if (g_web.hasArg("mute")) { g_muted = g_web.arg("mute").toInt() != 0; audio_set_muted(g_muted || g_night); }
    if (g_web.hasArg("save")) {
        Preferences p;
        p.begin("capsuleradar", false);
        p.putInt("vol", g_volume);
        p.putBool("mute", g_muted);
        p.end();
    }
    if (g_web.hasArg("test")) {
        if (g_web.arg("test").toInt() == 2) audio_selftest();   // long tone, ignores mute
        else audio_play(AUDIO_NEW);
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleAlerts() {   // what triggers the alert sound (live)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("mode")) g_alertMode   = constrain((int)g_web.arg("mode").toInt(), 0, 2);
    if (g_web.hasArg("prox")) {
        g_proximityKm = g_web.arg("prox").toFloat();   // km (0 = off)
        g_requeryKm = queryRadiusKm();                 // the query must cover the new alert circle
        setQueryCenter();
        g_requery = true;
    }
    if (g_web.hasArg("save")) {
        Preferences p;
        p.begin("capsuleradar", false);
        p.putInt("alertmode", g_alertMode);
        p.putFloat("proxkm", g_proximityKm);
        p.end();
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleIdle() {   // idle auto-dim timeout (seconds; 0 = never)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        const long s = g_web.arg("v").toInt();
        g_idleDimMs = (s <= 0) ? 0 : (uint32_t)s * 1000;
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putUInt("idledim", g_idleDimMs);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleUnits() {   // measurement units preset (live re-render)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_units = constrain((int)g_web.arg("v").toInt(), 0, 2);
        ui_set_units(g_units);
        ui_set_range_km(g_settings.rangeKm);   // refresh the zoom-button label
        ui_on_data_updated();                  // re-render card/list/stats in the new units
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putInt("units", g_units);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleTempUnit() {   // weather temperature unit (live re-render)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_tempUnit = constrain((int)g_web.arg("v").toInt(), 0, 2);
        ui_set_temp_unit(g_tempUnit);
        ui_on_data_updated();                  // re-render the weather view if it is on screen
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putInt("tempu", g_tempUnit);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleSweep() {   // show/hide the rotating sweep line (live)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_showSweep = g_web.arg("v").toInt() != 0;
        radar::setSweepEnabled(g_showSweep);          // loop()/core 1: safe to touch LVGL
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putBool("sweep", g_showSweep);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleClock() {   // idle clock on/off (live; off = the plain idle dim)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_clockOn = g_web.arg("v").toInt() != 0;      // loop() starts or ends it on its next pass
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putBool("clock", g_clockOn);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleTrail() {   // aircraft trail length 0/1/2/3 (live)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_trailLen = constrain((int)g_web.arg("v").toInt(), 0, 3);
        radar::setTrailLength(g_trailLen);
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putInt("traillen", g_trailLen);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleAltMin() {   // minimum-altitude feed filter, ft (applies from the next poll)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_minAltFt = constrain((int)g_web.arg("v").toInt(), 0, 60000);
        g_adsb.setMinAltFt((float)g_minAltFt);
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putInt("minalt", g_minAltFt);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleAltMax() {   // maximum-altitude feed filter, ft (applies from the next poll)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_maxAltFt = constrain((int)g_web.arg("v").toInt(), 0, 60000);
        g_adsb.setMaxAltFt((float)g_maxAltFt);
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putInt("maxalt", g_maxAltFt);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleMilOnly() {   // military-only feed filter (applies from the next poll)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_milOnly = g_web.arg("v").toInt() != 0;
        g_adsb.setMilitaryOnly(g_milOnly);
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putBool("milonly", g_milOnly);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleBigText() {   // accessibility: large fonts. Fonts are baked at UI creation,
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {    // so persist the flag and reboot cleanly to apply it.
        g_bigText = g_web.arg("v").toInt() != 0;
        Preferences p;
        p.begin("capsuleradar", false);
        p.putBool("bigtext", g_bigText);
        p.end();
        g_rebootAtMs = millis() + 1200;   // let this response reach the browser first
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleMaxAc() {   // max aircraft drawn on the scope (live)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_maxAc = constrain((int)g_web.arg("v").toInt(), 1, ADSB_MAX_AIRCRAFT);
        radar::setMaxOnScreen(g_maxAc);
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putInt("maxac", g_maxAc);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleAirports() {   // show/hide airport markers (live)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_showAirports = g_web.arg("v").toInt() != 0;
        radar::setAirportsEnabled(g_showAirports);
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putBool("airports", g_showAirports);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleFdSleep() {   // face-down sleep (screen off when flipped over) on/off
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_fdSleep = g_web.arg("v").toInt() != 0;
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putBool("fdsleep", g_fdSleep);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "OK");
}

static void handleGround() {   // hide/show on-ground aircraft (applies from the next feed poll)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_hideGround = g_web.arg("v").toInt() != 0;
        g_adsb.setHideGround(g_hideGround);
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putBool("hideground", g_hideGround);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleRotate() {   // arbitrary clockwise display rotation, applied live
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_rotation = constrain((int)g_web.arg("v").toInt(), 0, 359);
        display::setRotation((uint16_t)g_rotation);
        g_rotation = display::rotation();
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putInt("rotDeg", g_rotation);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

static void handleGps() {   // auto-set the centre point from the LC76G GPS (-G variant)
    if (refuseUnlessPageFetch()) return;
    if (g_web.hasArg("v")) {
        g_useGps = g_web.arg("v").toInt() != 0;
        if (g_web.hasArg("save")) {
            Preferences p;
            p.begin("capsuleradar", false);
            p.putBool("usegps", g_useGps);
            p.end();
        }
    }
    g_web.send(200, "text/plain", "ok");
}

// ---- Handy-App ("Lisas Radar" für Android, Ordner android/) ----
// GET /api/info: woran die App das Radar im WLAN erkennt (Name, Version, Standort). Nur lesen;
// ohne CORS-Header kann eine fremde Webseite die Antwort nicht auswerten.
static void handleApiInfo() {
    char b[256];
    snprintf(b, sizeof(b),
             "{\"app\":\"capsuleradar\",\"name\":\"%s\",\"version\":\"%s\",\"lat\":%.6f,\"lon\":%.6f,\"gps\":%s}",
             UI_APP_NAME, FW_VERSION, g_settings.homeLat, g_settings.homeLon, g_useGps ? "true" : "false");
    g_web.send(200, "application/json", b);
}

// POST /loc (lat, lon): der Standort des Handys wird der neue Mittelpunkt -- sofort, ohne
// Neustart, und dauerhaft gespeichert. Wie die Live-Einstellungen nur mit X-Radar-Header.
// War "GPS für den Standort verwenden" an, wird es ausgeschaltet, sonst würde das GPS den
// eben gesendeten Standort gleich wieder überschreiben.
static void handleLoc() {
    if (refuseUnlessPageFetch()) return;
    double lat = 0, lon = 0;
    if (!parseDoubleStrict(g_web.arg("lat").c_str(), &lat) || lat < -90.0 || lat > 90.0 ||
        !parseDoubleStrict(g_web.arg("lon").c_str(), &lon) || lon < -180.0 || lon > 180.0) {
        g_web.send(400, "application/json", "{\"ok\":false,\"error\":\"Breiten-/Längengrad ungültig\"}");
        return;
    }
    const bool gpsWasOn = g_useGps;
    Preferences p;
    p.begin("capsuleradar", false);
    p.putDouble("homeLat", lat);
    p.putDouble("homeLon", lon);
    if (gpsWasOn) p.putBool("usegps", false);
    p.end();
    g_useGps = false;
    g_settings.homeLat = lat; g_settings.homeLon = lon;   // radar, coastline, map, ISS follow
    g_requeryKm = queryRadiusKm();                        // as in the GPS re-centre path
    setQueryCenter();
    g_requery = true;                                     // adsb_task re-queries the new area
    Serial.printf("[app] new home %.5f, %.5f\n", lat, lon);
    g_web.send(200, "application/json", gpsWasOn ? "{\"ok\":true,\"gpsOff\":true}" : "{\"ok\":true,\"gpsOff\":false}");
}

// ---- Gespeicherte WLANs ----
// Der WLAN-Treiber merkt sich nur EIN Netz. Damit man am Gerät zwischen mehreren wählen kann
// (Zuhause, Büro, Handy-Hotspot), stehen bis zu WIFI_NETS_MAX Netze mit Passwort zusätzlich
// im NVS ("wifinets"). Beim Start wird das Netz des Treibers übernommen (auch eins aus einer
// älteren Firmware); neue kommen über das Einrichtungsportal dazu ("WLAN hinzufügen").
static const int WIFI_NETS_MAX = 5;
static String g_netSsid[WIFI_NETS_MAX], g_netPass[WIFI_NETS_MAX];
static int    g_netCount = 0;

static void netsSave() {
    Preferences p;
    p.begin("wifinets", false);
    p.putInt("n", g_netCount);
    for (int i = 0; i < g_netCount; ++i) {
        char k[4];
        snprintf(k, sizeof(k), "s%d", i); p.putString(k, g_netSsid[i]);
        snprintf(k, sizeof(k), "p%d", i); p.putString(k, g_netPass[i]);
    }
    p.end();
}

static void netsLoad() {
    Preferences p;
    p.begin("wifinets", true);
    g_netCount = constrain(p.getInt("n", 0), 0, WIFI_NETS_MAX);
    for (int i = 0; i < g_netCount; ++i) {
        char k[4];
        snprintf(k, sizeof(k), "s%d", i); g_netSsid[i] = p.getString(k, "");
        snprintf(k, sizeof(k), "p%d", i); g_netPass[i] = p.getString(k, "");
    }
    p.end();
}

// Remember a network: a known one gets its password updated, a new one goes in front
// (the oldest falls off when the list is full). Writes NVS only when something changed.
static void netsAdd(const String &ssid, const String &pass) {
    if (!ssid.length()) return;
    for (int i = 0; i < g_netCount; ++i) {
        if (g_netSsid[i] != ssid) continue;
        if (g_netPass[i] != pass) { g_netPass[i] = pass; netsSave(); }
        return;
    }
    const int n = min(g_netCount + 1, WIFI_NETS_MAX);
    for (int i = n - 1; i > 0; --i) { g_netSsid[i] = g_netSsid[i - 1]; g_netPass[i] = g_netPass[i - 1]; }
    g_netSsid[0] = ssid;
    g_netPass[0] = pass;
    g_netCount = n;
    netsSave();
}

static int netsCurrent() {   // index of the network in use (or the driver's saved one)
    const String cur = (WiFi.status() == WL_CONNECTED) ? WiFi.SSID() : g_wm.getWiFiSSID(true);
    for (int i = 0; i < g_netCount; ++i) if (g_netSsid[i] == cur) return i;
    return 0;
}

static int         netsCountCb() { return g_netCount; }
static const char *netsNameCb(int i) { return (i >= 0 && i < g_netCount) ? g_netSsid[i].c_str() : ""; }

// "WLAN hinzufügen": restart into the setup portal WITHOUT forgetting the saved networks.
static void wifiAddCb() {
    Preferences p;
    p.begin("capsuleradar", false);
    p.putBool("addwifi", true);
    p.end();
    Serial.println("[wifi] add network: restarting into the setup portal");
    g_rebootAtMs = millis() + 300;
}

// ---- Einstellungen-Seite am Gerät (ui.cpp, links vom Radar) ----
// Dieselbe Wirkung und dieselben NVS-Schlüssel wie die Web-Handler oben. Läuft wie diese in
// loop()/Kern 1 (LVGL-Ereignis), darf also LVGL und radar:: direkt anfassen.
static void nvsPutInt(const char *k, int v)   { Preferences p; p.begin("capsuleradar", false); p.putInt(k, v);  p.end(); }
static void nvsPutBool(const char *k, bool v) { Preferences p; p.begin("capsuleradar", false); p.putBool(k, v); p.end(); }

// Ton: one switch for level + mute. Aus = muted; Leise / Laut = fixed levels (the web page's
// slider still sets anything in between, shown here as whichever step it is nearer).
static const int SOUND_QUIET = 35, SOUND_LOUD = 85;

static int deviceSettingGet(int id) {
    switch (id) {
        case UI_SET_BRIGHT:     return g_brightnessDay;
        case UI_SET_SOUND:
            if (g_muted) return 0;
            if (BOARD_HAS_BUZZER) return 1;                       // a buzzer is just on / off
            return g_volume <= (SOUND_QUIET + SOUND_LOUD) / 2 ? 1 : 2;
        case UI_SET_ALERTS:     return g_alertMode;
        case UI_SET_UNITS:      return g_units;
        case UI_SET_TRAIL:      return g_trailLen;
        case UI_SET_ROTATE:     return ((g_rotation + 45) / 90) % 4;
        case UI_SET_SWEEP:      return g_showSweep ? 1 : 0;
        case UI_SET_AIRPORTS:   return g_showAirports ? 1 : 0;
        case UI_SET_HIDEGROUND: return g_hideGround ? 1 : 0;
        case UI_SET_CLOCK:      return g_clockOn ? 1 : 0;
        case UI_SET_WIFI:       return g_wifiOff ? 0 : 1;
        case UI_SET_WIFINET:    return netsCurrent();
        case UI_SET_GPS:        return g_useGps ? 1 : 0;
        case UI_SET_MAP:        return g_mapMode;
        case UI_SET_QUOTE:      return g_quoteOn ? 1 : 0;
        case UI_SET_OVERHEAD:   return g_overheadOn ? 1 : 0;
        case UI_SET_ISS:        return g_issOn ? 1 : 0;
        case UI_SET_NIGHT:      return g_nightMode;
        case UI_SET_BATTOFF:    return g_battOff;
        default:                return 0;
    }
}

static void deviceSettingSet(int id, int v, bool save) {
    switch (id) {
        case UI_SET_BRIGHT:
            g_brightnessDay = constrain(v, 5, 255);   // floor 5: 0 looks like a dead board
            applyBrightness();
            if (save) nvsPutInt("bright", g_brightnessDay);
            break;
        case UI_SET_SOUND:
            g_muted = (v == 0);
            if (v == 1 && !BOARD_HAS_BUZZER) g_volume = SOUND_QUIET;
            if (v == 2)                      g_volume = SOUND_LOUD;
            audio_set_volume(g_volume);
            audio_set_muted(g_muted || g_night);   // night mode keeps it quiet until morning
            nvsPutInt("vol", g_volume);
            nvsPutBool("mute", g_muted);
            if (!g_muted) audio_play(AUDIO_NEW);   // hear the new level
            break;
        case UI_SET_ALERTS:
            g_alertMode = constrain(v, 0, 2);
            nvsPutInt("alertmode", g_alertMode);
            break;
        case UI_SET_UNITS:
            g_units = constrain(v, 0, 2);
            ui_set_units(g_units);
            ui_set_range_km(g_settings.rangeKm);   // refresh the zoom-button label
            ui_on_data_updated();                  // card/list/stats in the new units
            nvsPutInt("units", g_units);
            break;
        case UI_SET_TRAIL:
            g_trailLen = constrain(v, 0, 3);
            radar::setTrailLength(g_trailLen);
            nvsPutInt("traillen", g_trailLen);
            break;
        case UI_SET_ROTATE:
            display::setRotation((uint16_t)(((v % 4) + 4) % 4 * 90));
            g_rotation = display::rotation();
            nvsPutInt("rotDeg", g_rotation);
            break;
        case UI_SET_SWEEP:
            g_showSweep = v != 0;
            radar::setSweepEnabled(g_showSweep);
            nvsPutBool("sweep", g_showSweep);
            break;
        case UI_SET_AIRPORTS:
            g_showAirports = v != 0;
            radar::setAirportsEnabled(g_showAirports);
            nvsPutBool("airports", g_showAirports);
            break;
        case UI_SET_HIDEGROUND:
            g_hideGround = v != 0;
            g_adsb.setHideGround(g_hideGround);   // applies from the next feed poll
            nvsPutBool("hideground", g_hideGround);
            break;
        case UI_SET_CLOCK:
            g_clockOn = v != 0;                   // loop() starts or ends it on its next pass
            nvsPutBool("clock", g_clockOn);
            break;
        case UI_SET_WIFI:
            if (v == 0 && !g_wifiOff) {
                // Off until switched on again or the next restart: never saved, so a power
                // cycle always brings the network (and the web page) back.
                g_wifiOff = true;
                if (g_wm.getConfigPortalActive()) g_wm.stopConfigPortal();
                WiFi.disconnect(true);            // true = radio off; the saved networks stay
                WiFi.mode(WIFI_OFF);
                Serial.println("[wifi] switched off on the settings page");
            } else if (v != 0 && g_wifiOff) {
                // Back on: a clean restart brings WiFi, mDNS, OTA and the web server up together.
                Serial.println("[wifi] switched on again -> restarting");
                g_rebootAtMs = millis() + 300;
            }
            break;
        case UI_SET_QUOTE:
            g_quoteOn = v != 0;
            nvsPutBool("quote", g_quoteOn);
            break;
        case UI_SET_OVERHEAD:
            g_overheadOn = v != 0;
            nvsPutBool("overhead", g_overheadOn);
            break;
        case UI_SET_ISS:
            g_issOn = v != 0;
            nvsPutBool("iss", g_issOn);
            break;
        case UI_SET_NIGHT:
            g_nightMode = constrain(v, 0, 3);
            nvsPutInt("night", g_nightMode);
            break;
        case UI_SET_BATTOFF:
            g_battOff = constrain(v, 0, 4);
            nvsPutInt("battoff2", g_battOff);
            break;
        case UI_SET_MAP:
            g_mapMode = constrain(v, 0, 2);       // loop() re-tints / hides; core 0 loads tiles only when on
            nvsPutInt("mapmode", g_mapMode);
            break;
        case UI_SET_GPS:                          // like the web page's "GPS für den Standort"
            g_useGps = v != 0;
            nvsPutBool("usegps", g_useGps);
            break;
        case UI_SET_WIFINET:
            if (g_wifiOff || v < 0 || v >= g_netCount) break;
            if (g_netSsid[v] == WiFi.SSID() && WiFi.status() == WL_CONNECTED) break;
            Serial.printf("[wifi] switching to '%s'\n", g_netSsid[v].c_str());
            WiFi.begin(g_netSsid[v].c_str(), g_netPass[v].c_str());   // also becomes the saved default
            break;
    }
}

// ---- browser OTA: upload an app .bin over WiFi and self-flash ----
static void handleUpdatePage() {
    g_web.send(200, "text/html",
        "<!DOCTYPE html><html><head><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>" UI_APP_NAME " - Update</title><style>"
        "body{background:radial-gradient(circle at 50% -10%,#0a1f15,#04100a 70%);color:#cdd6d1;"
        "font-family:system-ui,sans-serif;margin:0 auto;padding:20px;max-width:480px;min-height:100vh}"
        "h1{color:#1dff86;font-size:20px}.card{background:rgba(10,20,14,.85);border:1px solid #1f3a2b;border-radius:14px;padding:16px}"
        "input,button{width:100%;box-sizing:border-box;padding:11px;border-radius:8px;margin-top:8px;font-size:16px}"
        "input{background:#0c1a12;color:#eafff3;border:1px solid #2a4a39}"
        "button{border:0;background:#1dff86;color:#04140b;font-weight:700}"
        "#bar{height:12px;background:#0c1a12;border-radius:6px;overflow:hidden;margin-top:14px;display:none}"
        "#fill{height:100%;width:0;background:#1dff86;transition:width .2s}#msg{margin-top:10px;color:#9affc8;font-size:13px}"
        "a{color:#1dff86}p{color:#9affc8;font-size:13px}"
        "</style></head><body><h1>Firmware-Update (OTA)</h1><div class=card>"
        "<p>Die <b>App-Firmware</b> <code>CapsuleRadar-ota*.bin</code> aus dem GitHub-Release hochladen. "
        "NICHT das komplette Flash-Image (<code>CapsuleRadar-esp32s3*.bin</code>) verwenden.</p>"
        "<input type=file id=f accept='.bin'>"
        "<button onclick=u()>Über WLAN aktualisieren</button>"
        "<div id=bar><div id=fill></div></div><div id=msg></div></div>"
        "<p style='text-align:center;margin-top:14px'><a href=/>&larr; Zurück zu den Einstellungen</a></p>"
        "<script>function u(){var f=document.getElementById('f').files[0];if(!f){return}"
        "var x=new XMLHttpRequest(),fd=new FormData();fd.append('f',f);"
        "document.getElementById('bar').style.display='block';"
        "x.upload.onprogress=function(e){if(e.lengthComputable)document.getElementById('fill').style.width=(e.loaded/e.total*100)+'%'};"
        "x.onload=function(){var t=x.responseText;document.getElementById('msg').innerText=t=='OK'?'OK - Neustart...':t;};"
        "x.onerror=function(){document.getElementById('msg').innerText='Hochladen fehlgeschlagen'};"
        "x.open('POST','/update');x.send(fd);}</script></body></html>");
}

static void handleUpdateUpload() {
    HTTPUpload &up = g_web.upload();
    if (up.status == UPLOAD_FILE_START) {
        g_updateDone = false;
        g_updateBlocked = requestCrossSite();   // can't answer from here: 403 goes out on completion
        if (g_updateBlocked) { Serial.println("[update] upload refused (cross-site)"); return; }
        Serial.printf("[update] start: %s\n", up.filename.c_str());
        // An earlier upload that never reached END (page closed, WiFi drop) leaves Update
        // "running"; begin() then fails and EVERY later upload bricks at 0 % until a
        // reboot. Abort any stale session first, then start clean.
        if (Update.isRunning()) Update.abort();
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
    } else if (up.status == UPLOAD_FILE_WRITE) {
        if (!g_updateBlocked && Update.isRunning() &&
            Update.write(up.buf, up.currentSize) != up.currentSize) Update.printError(Serial);
    } else if (up.status == UPLOAD_FILE_END) {
        if (g_updateBlocked) return;           // refused above: nothing to finish
        g_updateDone = Update.end(true);
        if (g_updateDone) Serial.printf("[update] done: %u bytes\n", (unsigned)up.totalSize);
        else Update.printError(Serial);
    } else if (up.status == UPLOAD_FILE_ABORTED) {
        // The browser gave up mid-stream. Free the writer so the NEXT upload can begin.
        Update.abort();
        Serial.println("[update] upload aborted");
    }
}

// ---- WiFi: join the strongest access point, not the first one heard ----
// The core's STA default is a fast scan, which joins the FIRST access point that answers with
// our SSID. On a mesh (several nodes, one SSID, often one 2.4 GHz channel) that can be a far
// node with a weak link while a strong one sits next to the radar. Scan every channel and pick
// by signal instead; it costs a second or two at connect time.
// setScanMethod/setSortMethod only apply when new credentials are entered (WiFi.begin(ssid,
// pass)). Reconnecting with SAVED credentials (WiFiManager's autoConnect, our background
// retry, the driver's auto-reconnect) reuses the stored driver config, so patch that too.
static void wifi_prefer_strongest_ap() {
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    if (!WiFi.mode(WIFI_STA)) return;             // the driver must be up to read its config
    wifi_config_t conf;
    if (esp_wifi_get_config(WIFI_IF_STA, &conf) != ESP_OK) return;
    if (conf.sta.scan_method == WIFI_ALL_CHANNEL_SCAN &&
        conf.sta.sort_method == WIFI_CONNECT_AP_BY_SIGNAL) return;   // already set: no flash write
    conf.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    conf.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    if (esp_wifi_set_config(WIFI_IF_STA, &conf) == ESP_OK)
        Serial.println("[wifi] saved network set to join the strongest access point");
}

void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println("\nCapsule Radar boot  fw " FW_VERSION "  board " BOARD_NAME);

    if (PIN_LCD_SCLK < 0 || PIN_I2C_SDA < 0) {
        Serial.println("[!] Pins in config.h are still -1. Copy them from the Waveshare demo.");
    }
    Serial.printf("PSRAM: %u bytes free\n", (unsigned)ESP.getFreePsram());
    mbedtls_platform_set_calloc_free(tls_calloc, tls_free);   // before any TLS use

    loadSettings();
    route_cache_begin();   // clear stale route cache if the label format changed

    // --- Display + LVGL (M0) ----------------------------------------------
    // CO5300 AMOLED over QSPI + LVGL draw buffers in PSRAM, then a hello screen.
    // The panel is powered from the always-on DC1 rail, so it lights without the
    // PMIC. Touch (CST9217 indev) + AXP2101 come in later milestones.
    if (!display::begin()) {
        Serial.println("[!] display::begin() failed — check QSPI pins / power.");
    } else if (display::sweepAvailable()) {
        radar::setSweepCompositor(display::sweepConfig, display::sweepTick, display::sweepAngleDeg);   // per-pixel sweep (display.cpp)
    }

    // restore the saved theme, then persist any future change
    {
        Preferences p;
        p.begin("capsuleradar", true);
        const int t = p.getInt("theme", THEME_PHOSPHOR);
        g_showSweep = p.getBool("sweep", true);
        g_showAirports = p.getBool("airports", true);
        g_hideGround = p.getBool("hideground", false);
        g_minAltFt = p.getInt("minalt", 0);
        g_maxAltFt = p.getInt("maxalt", 0);
        g_lastView = p.getInt("lastview", 0);
        g_milOnly = p.getBool("milonly", false);
        g_wxKm = p.getInt("wxkm", WX_ZOOM_DEFAULT_KM);
        g_battOff = constrain(p.getInt("battoff2", BATT_OFF_DEFAULT), 0, 4);   // new scale (de18): new key
        // Migrate the old quarter-turn setting (rot=0..3) without changing existing
        // installations' orientation. New firmware stores actual degrees separately.
        g_rotation = p.isKey("rotDeg") ? p.getInt("rotDeg", 0) : p.getInt("rot", 0) * 90;
        g_rotation = constrain(g_rotation, 0, 359);
        p.end();
        radar::setTheme(t);
        radar::setSweepEnabled(g_showSweep);
        radar::setAirportsEnabled(g_showAirports);
        g_adsb.setHideGround(g_hideGround);
        g_adsb.setMinAltFt((float)g_minAltFt);
        g_adsb.setMaxAltFt((float)g_maxAltFt);
        g_adsb.setMilitaryOnly(g_milOnly);
        // restore the last active view (car installs power-cycle constantly) and keep
        // remembering it; NVS write only when the view actually changes.
        ui_set_wx_zoom(g_wxKm);
        ui_set_wx_zoom_cb([](int km) {          // Regenradar-Zoom: remember it, fetch at once
            g_wxKm = km;
            g_wxRefetch = true;
            Preferences q;
            q.begin("capsuleradar", false);
            q.putInt("wxkm", km);
            q.end();
        });
        ui_show_view(g_lastView);
        ui_set_view_changed_cb([](int idx) {
            if (idx >= 4) return;   // settings, photo and ISS pages are never the start view after a reboot
            if (g_viewAuto) return;  // only the idle clock moved the page: nothing to remember
            if (idx == g_lastView) return;
            g_lastView = idx;
            Preferences q;
            q.begin("capsuleradar", false);
            q.putInt("lastview", idx);
            q.end();
        });
        radar::setTrailLength(g_trailLen);
        radar::setMaxOnScreen(g_maxAc);
        display::setRotation((uint16_t)g_rotation);
        g_rotation = display::rotation();
    }
    radar::setThemeChangedCb(saveTheme);
#if BOARD_HAS_AUDIO
    ui_set_settings_sound(2);                    // speaker: Aus / Leise / Laut
#elif BOARD_HAS_BUZZER
    ui_set_settings_sound(1);                    // buzzer: Aus / An
#else
    ui_set_settings_sound(0);                    // no sound at all: no sound rows
#endif
    ui_set_settings_wifi_cb(netsCountCb, netsNameCb, wifiAddCb);
    ui_set_follow_cb(followCb);                  // the eye on the detail card
    ui_set_settings_cb(deviceSettingGet, deviceSettingSet);   // the settings page left of the radar
    ui_set_range_cb(onRangeChange);              // on-screen zoom button
    ui_set_units(g_units);                       // apply saved unit preset
    ui_set_temp_unit(g_tempUnit);                // and the weather temperature unit
    ui_set_range_km(g_settings.rangeKm);         // show the loaded range
    // (power-off button: registered below, only when the PMIC actually answered)

    imu_begin();       // face-down sleep (no-op if the IMU isn't detected)
    g_pmicOk = battery_begin();   // AXP2101 (false if it did not answer)
#if BOARD_HAS_PMIC
    // Power-off drives the AXP2101, so offer the Stats button only when one answered
    // (a null callback keeps it hidden; the web /poweroff also answers 501 below).
    if (g_pmicOk)
        ui_set_poweroff_cb([]() { g_powerOffAtMs = millis() + 600; });   // let 'Powering off' render first
#endif
    gps_begin();       // LC76G GNSS (no-op if not the -G variant)
    ui_set_gps_present(gps_present());   // settings page: GPS switch + signal line
    gps_set_idle_hook(display::sweepTick);   // keep the sweep moving during GPS reads (it never touches I2C)
    battery_enable_codec_rail();   // power the ES8311 analog rail before audio init

    setenv("TZ", g_tz.c_str(), 1); tzset();   // SAVED zone (not the Spain default): right clock before NTP
    rtc_begin();
    rtc_seed_clock();                   // offline clock/date from the PCF85063
    // The system clock may be RTC-seeded (looks valid, might drift). Only a real SNTP
    // sync may write the RTC back — the callback flags each sync, the 5 s tick (core 1)
    // does the I2C write, at most hourly.
    sntp_set_time_sync_notification_cb([](struct timeval *tv) {
        g_rtcSyncPending = true;   // SNTP task context: flag only, no I2C here
    });
    if (audio_begin()) {                // ES8311 alert pings (no-op if codec absent)
        audio_set_volume(g_volume);
        audio_set_muted(g_muted);
    }

    // --- Radar UI ----------------------------------------------------------
    // radar::init() runs inside display::begin() (LVGL must be up first).

    // --- WiFi (captive portal, non-blocking) ------------------------------
    // First boot opens the "CapsuleRadar-Setup" AP to enter WiFi creds. Non-blocking
    // so the radar keeps animating while you configure WiFi from your phone.
    g_wm.setConfigPortalBlocking(false);
    g_wm.setTitle(UI_APP_NAME);
    // light phosphor-green theme for the captive portal (small CSS, injected into <head>)
    g_wm.setCustomHeadElement(
        "<style>"
        "body{background:#06100a;color:#cdd6d1;font-family:system-ui,sans-serif}"
        "h1,h2,h3{color:#1dff86}"
        "button,input[type=submit],.btn{background:#1dff86!important;color:#04140b!important;"
        "border:0!important;border-radius:8px!important;font-weight:700}"
        "input,select{background:#0c1a12!important;color:#eafff3!important;"
        "border:1px solid #2a4a39!important;border-radius:8px!important}"
        "a{color:#1dff86}.q{filter:hue-rotate(90deg)}"
        "</style>");
    // After the portal saves new credentials, reboot for a clean start: WiFiManager's
    // own port-80 server (and mDNS) don't cleanly hand over to our web server / STA
    // interface in non-blocking mode, so the config page is flaky until a fresh boot.
    g_wm.setSaveConfigCallback([]() {
        Serial.println("[wifi] new credentials saved -> rebooting for a clean web/mDNS start");
        g_rebootAtMs = millis() + 2500;   // let the portal deliver its 'saved' page first
    });
    wifi_prefer_strongest_ap();
    netsLoad();
    if (g_wm.getWiFiIsSaved()) netsAdd(g_wm.getWiFiSSID(true), g_wm.getWiFiPass(true));   // incl. one saved by older firmware
    bool addWifi = false;
    {
        Preferences p;
        p.begin("capsuleradar", false);
        addWifi = p.getBool("addwifi", false);
        if (addWifi) p.remove("addwifi");
        p.end();
    }
    if (addWifi) {
        // "WLAN hinzufügen" on the settings page: open the portal straight away and keep the
        // background reconnect away from the radio for a while so a phone can use the portal.
        Serial.println("[wifi] setup portal opened to add a network - join '" SETUP_AP_NAME "'");
        g_wm.startConfigPortal(SETUP_AP_NAME);
        g_bootedIntoPortal = true;
        g_addingWifiUntil = millis() + 5UL * 60UL * 1000UL;
    } else if (g_wm.autoConnect(SETUP_AP_NAME)) {
        Serial.println("[wifi] connected");
    } else {
        Serial.println("[wifi] config portal open - join '" SETUP_AP_NAME "' to set WiFi; UI stays live");
        g_bootedIntoPortal = true;   // saved WiFi may just not be up yet (car hotspot) -> loop() retries it
    }

    // --- OTA ---------------------------------------------------------------
    // ArduinoOTA is started from loop() once WiFi connects (see otaUp there).

    // --- ADS-B client + task ----------------------------------------------
    map_bg_begin();       // map buffers in PSRAM (~0.9 MB); tiles load once WiFi is up
    g_cartoKey.trim();
    map_client_set_carto_key(g_cartoKey.c_str());
    map_bg_set_source(g_cartoKey.length() ? MAP_SRC_CARTO : MAP_SRC_OSM);   // no key: OpenStreetMap
    user_photo_begin();   // LittleFS + first decode of the own photo (on core 0, once adsb_task runs)
    dayLoad();            // today's records survive a restart (LittleFS is up now)
    dayPublish();         // ... and show them on the Stats page

    float queryKm = queryRadiusKm();
    g_queryLat = g_settings.homeLat; g_queryLon = g_settings.homeLon;
    g_adsb.begin(g_settings.homeLat, g_settings.homeLon, queryKm);
    wx_radar_begin();
    cloud_image_begin();
    g_ac_mutex = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(adsb_task, "adsb", ADSB_TASK_STACK_BYTES, nullptr, 1, nullptr, 0);  // TLS needs a big stack

    // configuration web page (http://capsuleradar.local/)
    g_web.on("/", handleRoot);
    g_web.on("/save", HTTP_POST, handleSave);
    g_web.on("/wifi", HTTP_POST, handleWifi);
    g_web.on("/bright", handleBright);
    g_web.on("/vol", handleVol);
    g_web.on("/alerts", handleAlerts);
    g_web.on("/idle", handleIdle);
    g_web.on("/clock", handleClock);
    g_web.on("/fdsleep", handleFdSleep);
    g_web.on("/sweep", handleSweep);
    g_web.on("/airports", handleAirports);
    g_web.on("/ground", handleGround);
    g_web.on("/altmin", handleAltMin);
    g_web.on("/altmax", handleAltMax);
    g_web.on("/milonly", handleMilOnly);
    g_web.on("/trail", handleTrail);
    g_web.on("/maxac", handleMaxAc);
    g_web.on("/bigtext", handleBigText);
    g_web.on("/rotate", handleRotate);
    g_web.on("/poweroff", HTTP_POST, []() {
        if (refuseIfCrossSite()) return;
#if !BOARD_HAS_PMIC
        g_web.send(501, "text/plain; charset=utf-8", "Ausschalten wird auf diesem Board nicht unterstützt");
#else
        // Registered the Stats button on the same condition (setup): driving the
        // AXP2101 shutdown is the ONLY power-off path this firmware has.
        if (!g_pmicOk) { g_web.send(501, "text/plain; charset=utf-8", "Ausschalten nicht möglich: PMIC nicht erkannt"); return; }
        g_web.send(200, "text/plain", "powering off");
        g_powerOffAtMs = millis() + 800;
#endif
    });
    g_web.on("/gps", handleGps);
    g_web.on("/api/info", HTTP_GET, handleApiInfo);
    g_web.on("/loc", HTTP_POST, handleLoc);
    g_web.on("/units", handleUnits);
    g_web.on("/tempu", handleTempUnit);
    g_web.on("/photo.jpg", HTTP_GET, []() {
        File f = LittleFS.open(user_photo_path(), "r");
        if (!f) { g_web.send(404, "text/plain", "kein Foto"); return; }
        g_web.sendHeader("Cache-Control", "no-store");
        g_web.streamFile(f, "image/jpeg");
        f.close();
    });
    g_web.on("/photo", HTTP_POST,
        []() {
            const bool refused = g_photoBlocked || requestCrossSite();
            const bool seen = g_photoSeen;
            g_photoBlocked = g_photoSeen = false;
            if (refused) { g_web.send(403, "text/plain", "cross-site request rejected"); return; }
            g_web.send(200, "text/plain; charset=utf-8",
                       (seen && user_photo_upload_ok()) ? "Foto gespeichert. Auf dem Gerät zwei Seiten links vom Radar."
                                              : "Foto konnte nicht gespeichert werden.");
        },
        []() {
            HTTPUpload &up = g_web.upload();
            if (up.status == UPLOAD_FILE_START) { g_photoBlocked = requestCrossSite(); g_photoSeen = true; }
            if (g_photoBlocked) return;
            user_photo_upload_chunk((int)up.status, up.buf, up.currentSize);
        });
    g_web.on("/photodel", HTTP_POST, []() {
        if (refuseIfCrossSite()) return;
        user_photo_delete();
        g_web.send(200, "text/plain; charset=utf-8", "Foto gelöscht");
    });
    g_web.on("/update", HTTP_GET, handleUpdatePage);
    g_web.on("/update", HTTP_POST,
        []() {
            // Check the request itself too: a POST with no file part never reaches the
            // upload handler, and used to answer "OK" and reboot the device.
            const bool refused = g_updateBlocked || requestCrossSite();
            const bool ok = !refused && g_updateDone;
            g_updateBlocked = g_updateDone = false;
            if (refused) { g_web.send(403, "text/plain", "cross-site request rejected"); return; }
            g_web.send(200, "text/plain", ok ? "OK" : "FAIL");
            delay(800);
            if (ok) ESP.restart();
        },
        handleUpdateUpload);
    // The CSRF guards read Sec-Fetch-Site / Origin / X-Radar; make the server collect them.
    static const char *WEB_GUARD_HDRS[] = {"Sec-Fetch-Site", "Origin", WEB_PAGE_HDR};
    g_web.collectHeaders(WEB_GUARD_HDRS, sizeof(WEB_GUARD_HDRS) / sizeof(WEB_GUARD_HDRS[0]));
    g_web.begin();

    applyBrightness();   // display::begin() opens at BRIGHTNESS_DEFAULT; honour the saved value

    Serial.println("setup done");
}

void loop() {
    display::loop();                // drive LVGL (render dirty areas + run timers)
    audio_loop();                   // time the buzzer's beeps (boards with one)
    g_wm.process();                 // service the WiFi config portal (non-blocking)
    g_web.handleClient();           // serve the configuration web page
    if (g_useGps) gps_poll();       // pull NMEA from the LC76G (only when GPS auto-location is on)

    // scheduled reboot after a fresh WiFi config (see setSaveConfigCallback)
    if (g_rebootAtMs && (int32_t)(millis() - g_rebootAtMs) >= 0) { delay(50); ESP.restart(); }
    if (g_powerOffAtMs && (int32_t)(millis() - g_powerOffAtMs) >= 0) {
        g_powerOffAtMs = 0;
        // The button lives on the Stats view, so the remembered view would bring the radar
        // back up on Stats every time. A deliberate power-off starts again on the radar.
        if (g_lastView != 0) {
            g_lastView = 0;
            Preferences q;
            q.begin("capsuleradar", false);
            q.putInt("lastview", 0);
            q.end();
        }
        battery_power_off();
    }

    // Car use: the saved WiFi often appears 30-60 s AFTER boot (vehicle hotspot). If we booted
    // into the portal despite having saved credentials, keep retrying them in the background;
    // once the network shows up, reboot for a clean start (same rationale as the post-config
    // reboot: WiFiManager's portal server doesn't hand port 80 / mDNS over cleanly).
    if (g_bootedIntoPortal && !g_rebootAtMs && !g_wifiOff) {
        static uint32_t lastRetry = 0;
        static int attempt = 0;
        const bool adding = g_addingWifiUntil && (int32_t)(millis() - g_addingWifiUntil) < 0;
        if (WiFi.status() == WL_CONNECTED) {
            Serial.println("[wifi] saved network appeared -> restarting for a clean start");
            g_rebootAtMs = millis() + 800;
        } else if (!adding && millis() - lastRetry > 20000UL && (g_wm.getWiFiIsSaved() || g_netCount > 0)) {
            lastRetry = millis();
            // The usual network first, then the other remembered ones in turn (whichever is
            // around: home, office, phone hotspot).
            const int k = (g_netCount > 1) ? attempt % g_netCount : 0;
            attempt++;
            if (k == 0 || g_netCount <= 1) {
                Serial.println("[wifi] retrying saved network in the background...");
                WiFi.begin();                 // uses the stored credentials
            } else {
                Serial.printf("[wifi] trying remembered network '%s'...\n", g_netSsid[k].c_str());
                WiFi.begin(g_netSsid[k].c_str(), g_netPass[k].c_str());
            }
        }
    }

    { const uint16_t *px; if (user_photo_take(&px)) ui_set_user_photo(px); }   // own photo decoded on core 0
    { const RadarSettings v = viewSettings();   // the map follows the radar centre
      map_bg_set_view(v.homeLat, v.homeLon, v.rangeKm, (float)v.rotationDeg); }
    map_bg_ui_tick(g_mapMode);           // take/tint new map pictures (built on core 0)

    // OTA: set up once WiFi is up, then service it every loop (flash over the air)
    static bool otaUp = false;
    if (!otaUp && WiFi.status() == WL_CONNECTED) {
        ArduinoOTA.setHostname(DEVICE_HOSTNAME);       // -> DEVICE_HOSTNAME.local (registers mDNS)
        ArduinoOTA.begin();
        MDNS.addService("http", "tcp", 80);            // advertise the config web page
        otaUp = true;
        Serial.println("[ota] ready: pio run -e " BOARD_PIO_ENV "-ota -t upload");
    }
    if (otaUp) ArduinoOTA.handle();

    // Push a fresh ADS-B snapshot to the radar (copy under the mutex, render outside).
    if (g_acDirty) {
        if (xSemaphoreTake(g_ac_mutex, pdMS_TO_TICKS(5)) == pdTRUE) {
            g_snap.swap(g_aircraft);   // O(1) handoff under the lock; render on g_snap outside it.
            g_acDirty = false;         // g_aircraft now holds the previous snapshot (overwritten next poll)
            xSemaphoreGive(g_ac_mutex);
            followTick();                          // following a plane: maybe move the centre to it
            overheadTick();                        // "Gerade über dir"
            dayTick();                             // today's records
            radar::update(g_snap, viewSettings()); // rebuild the glyph/trail layer
            ui_on_data_updated();              // refresh card/list/stats
            checkAudioEvents();                // ping new-in-range / emergency / military
        }
    }
    if (g_weatherDirty) {
        g_weatherDirty = false;
        ui_on_data_updated();
    }
    if (g_warnDirty) {                         // DWD warnings: page + a hint for each new one
        g_warnDirty = false;
        ui_on_data_updated();
        warnTick();
    }
    if (g_wxRadarDirty) {
        g_wxRadarDirty = false;
        ui_on_data_updated();
    }
    if (g_cloudImageDirty) {
        g_cloudImageDirty = false;
        ui_on_data_updated();
    }
    issPageTick();                             // ISS page: new position / orbit track
    g_wxView = ui_weather_view();              // core 0 fetches radar/cloud images only while shown

    // periodic: HUD clock + wifi/battery indicators
    static uint32_t lastStatus = 0;
    if (millis() - lastStatus > 5000) {
        lastStatus = millis();
#if DEBUG_MEM
        static uint32_t lastFrames = 0;
        const uint32_t fr = display_frames();
        const unsigned fps = (fr - lastFrames) / 5;
        lastFrames = fr;
        Serial.printf("[mem] heap %u (min %u, biggest %u) | psram %u free | up %lus | aircraft %d | fps %u\n",
                      (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                      (unsigned)ESP.getFreePsram(), (unsigned long)(millis() / 1000),
                      (int)g_snap.size(), fps);
#endif
        char clk[8] = "--:--";
        struct tm ti;
        const bool haveTime = getLocalTime(&ti, 0);
        if (haveTime) {
            snprintf(clk, sizeof(clk), "%02d:%02d", ti.tm_hour, ti.tm_min);
            char date[20];
            strftime(date, sizeof(date), "%d.%m.%Y", &ti);   // z. B. "08.06.2026"
            ui_set_date(date);
            nightTick(ti);
            issTick();
            // Spruch des Tages: once a day, until OK. Not during the boot splash.
            const long today = (long)(ti.tm_year + 1900) * 10000L + (ti.tm_mon + 1) * 100L + ti.tm_mday;
            if (g_quoteOn && today != g_quoteDone && today != g_quoteShowing && ti.tm_year >= 125 &&
                millis() > 5000UL) {
                char title[64];
                const char *q = quote_for_date(ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday, title, sizeof(title));
                g_quoteShowing = today;
                ui_show_message(title, q, []() {
                    g_quoteDone = g_quoteShowing;
                    Preferences p;
                    p.begin("capsuleradar", false);
                    p.putLong("quoteday", g_quoteDone);
                    p.end();
                });
            }
        }
        const bool wifiUp = (WiFi.status() == WL_CONNECTED);
        const int  rssi   = wifiUp ? (int)WiFi.RSSI() : -127;
        // "fresh" = we got aircraft data recently. Catches a stalled feed (weak WiFi dropping
        // polls intermittently) that never trips the consecutive-fail counter -> aircraft
        // freeze but the icon would otherwise stay white.
        const bool feedFresh = wifiUp && (millis() - g_lastFeedOkMs < 18000UL);
        ui_set_status(wifiUp, feedFresh, rssi, clk);
        char net[112];
        if (WiFi.status() == WL_CONNECTED)
            // IP + the active centre point (helps users verify what actually got saved)
            snprintf(net, sizeof(net), "Einstellungen unter\n" DEVICE_HOSTNAME ".local\n%s  |  %.5f, %.5f",
                     WiFi.localIP().toString().c_str(), g_settings.homeLat, g_settings.homeLon);
        else if (g_wifiOff)
            snprintf(net, sizeof(net), "WLAN ist aus\n(Einstellungen links vom Radar)");
        else
            snprintf(net, sizeof(net), "WLAN einrichten:\nmit " SETUP_AP_NAME " verbinden");
        ui_set_netinfo(net);
        if (wifiUp) {   // QR code on the settings page: the IP works on every phone (.local not always)
            char url[40];
            snprintf(url, sizeof(url), "http://%s/", WiFi.localIP().toString().c_str());
            ui_set_settings_url(url);
        } else {
            ui_set_settings_url("");
        }
        ui_set_feed_source(g_adsb.lastHost());   // Stats "Feed" line: who served the last data
        const bool bpresent = battery_present();
        ui_set_battery(battery_percent(), battery_charging(), bpresent);
        // "On battery" must mean USB is absent, not "not charging": isCharging() goes
        // false once the battery is FULL, which used to slow polling to 5 s on a
        // USB-tethered, fully charged device.
        g_onBattery = bpresent && !battery_vbus_in();
        // GPS HUD/Stats: 0 = off/no module (hidden), 1 = acquiring, 2 = fix
        const int gpsState = (!g_useGps || !gps_present()) ? 0 : (gps_has_fix() ? 2 : 1);
        ui_set_gps(gpsState, gps_satellites(), gps_altitude_m());
        // Write the RTC only after a REAL SNTP sync (flagged by the callback in setup),
        // and at most hourly — the boot clock is RTC-seeded and looks valid too, which
        // used to let the 5 s tick write drift right back over a good time source.
        static uint32_t lastRtcWriteMs = 0;
        if (g_rtcSyncPending &&
            (lastRtcWriteMs == 0 || millis() - lastRtcWriteMs >= 3600000UL)) {
            time_t now = time(nullptr);
            struct tm utc;
            gmtime_r(&now, &utc);
            if (now > 1700000000L && rtc_write(&utc)) {   // sanity: a synced clock is past 2023
                g_rtcSyncPending = false;                 // cleared only on success: retry on I2C error
                lastRtcWriteMs = millis();
                Serial.println("[rtc] saved NTP time");
            }
        }
        // GPS auto-location (-G variant): re-centre the radar when the fix moves enough.
        if (g_useGps) {
            double glat, glon;
            if (gps_location(&glat, &glon) &&
                geo::haversineKm(g_settings.homeLat, g_settings.homeLon, glat, glon) > 1.0) {
                g_settings.homeLat = glat; g_settings.homeLon = glon;   // radar/coastline recenter
                // re-query the new area — set the radius too (same formula as boot/zoom), or
                // adsb_task would re-begin with a stale/zero g_requeryKm and fetch 0 aircraft.
                g_requeryKm = queryRadiusKm();
                setQueryCenter();
                g_requery = true;                                       // adsb_task re-queries the new area
                Serial.printf("[gps] re-centred to %.4f, %.4f\n", glat, glon);
            }
        }
    }

    // face-down -> screen off (IMU); flip face-up or touch to wake (see facedown_sleep.h)
    static uint32_t lastImu = 0;
    static FaceDownSleep faceDown;
    const uint32_t nowImu = millis();
    if (nowImu - lastImu > FACEDOWN_CHECK_MS) {
        const bool touched = touchedSinceLastCheck(display::inactiveMs(), nowImu - lastImu);
        lastImu = nowImu;
        int16_t az = 0;
        const bool haveAz = imu_read_az(&az);
        faceDown.update(haveAz, az, touched, g_fdSleep);   // g_fdSleep: web toggle
        g_asleep = faceDown.asleep();   // applyBrightness() below: dark (0) also makes a touch only wake it
    }

    // Idle: the clock, or the plain dim. Checked on every pass, so the touch that wakes the
    // radar sends the clock away at once. The clock needs the radar view on screen and a
    // known time (radar::setClock refuses without one, and is asked again next pass).
    g_idle = g_idleDimMs > 0 && display::inactiveMs() > g_idleDimMs;
    // The idle clock lives on the radar page. Idle on another page (list, stats, weather, ISS)
    // -> go to the radar for the clock, and back to that page with the next touch. Not from
    // the settings (they would close) or the photo page (it may be meant to stay up).
    static int clockReturn = -1;
    if (g_clockOn && g_idle && clockReturn < 0 && !ui_message_up()) {
        const int v = ui_current_view();
        if (v == 1 || v == 2 || v == 3 || v == 6) {
            clockReturn = v;
            g_viewAuto = true; ui_show_view(0); g_viewAuto = false;
        }
    }
    if (!g_idle && clockReturn >= 0) {
        g_viewAuto = true; ui_show_view(clockReturn); g_viewAuto = false;
        clockReturn = -1;
    }
    const bool wantClock = g_clockOn && g_idle && ui_sweep_visible();
    g_clockHold = wantClock && radar::emergencyInRange();      // an emergency nearby: radar stays up
    const bool showClock = wantClock && !g_clockHold;
    if (showClock != radar::clockRequested() && radar::setClock(showClock))
        Serial.println(showClock ? "[clock] idle: radar -> clock" : "[clock] radar is back");
    powerTick();
    applyBrightness();

    delay(5);
}
