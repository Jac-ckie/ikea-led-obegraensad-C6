#pragma once

// Zigbee support, only on chips with an 802.15.4 radio (ESP32-C6). Enabled by
// the build flag ZIGBEE_MODE_ED, see env:firebeetle2-esp32c6-zigbee.
//
// The lamp joins as a color dimmable light: on/off and level control the
// display unless that is switched off in the Web GUI, the color picks a plugin.
#ifdef ZIGBEE_MODE_ED

#include <ESPAsyncWebServer.h>

// Adds /zigbee and /api/zigbee
void initZigbeeWeb(AsyncWebServer &server);

// Call before the WiFi is started. The chip has one antenna, and searching for a
// network fails while WiFi uses it, so the lamp joins its hub first. Blocks for
// up to two minutes while it looks for one.
void startZigbee();

// true once the lamp was in a WiFi
bool isWiFiKnown();
void setWiFiKnown(bool known);

// Connects to the stored WiFi. Returns false if the setup portal has to open: there
// is no stored WiFi, it cannot be reached or the portal was asked for with the BOOT
// button. A lamp that is in a Zigbee network goes on without WiFi instead, as the
// access point of the portal does not work next to Zigbee.
bool connectKnownWiFi();
// Shows that the setup portal is open
void showPortalStatus();
// Call after the portal connected the lamp, the next start looks for a hub again
void finishWiFiSetup();

// Call when the WiFi is set up and all plugins are registered
void startZigbeeTask();

#endif
