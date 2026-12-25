#ifdef ZIGBEE_MODE_ED

#include "zigbee_light.h"

#include <ArduinoJson.h>
#include <Preferences.h>
#include <WiFi.h>
#include <Zigbee.h>
#include <algorithm>
#include <atomic>
#include <esp_coexist.h>
#include <esp_core_dump.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <memory>
#include <mutex>
#include <vector>

#include "PluginManager.h"
#include "scheduler.h"
#include "screen.h"
#include "storage.h"
#include "webhandler.h"
#include "websocket.h"

namespace
{
constexpr uint8_t ENDPOINT = 10;
// a hub fades to a new color in several steps, act on the final one only
constexpr uint32_t SETTLE_MS = 600;
constexpr uint32_t BRIGHTNESS_STORE_MS = 2000;
constexpr uint32_t RESET_HOLD_MS = 5000;
// a shorter press of the BOOT button opens the WiFi setup portal
constexpr uint32_t PORTAL_PRESS_MIN_MS = 50;
constexpr uint32_t PORTAL_PRESS_MAX_MS = 2000;
constexpr uint32_t CONNECT_MS = 12000;
constexpr int CONNECT_ATTEMPTS = 4;
constexpr uint32_t PAIRING_MS = 120000;
constexpr uint32_t REJOIN_MS = 10000;
// a hub reads out a new device after it joined, give it time without WiFi
constexpr uint32_t INTERVIEW_MS = 25000;
// after this many crashes in a row the lamp starts without Zigbee
constexpr uint8_t MAX_CRASHES = 3;
constexpr uint32_t STABLE_MS = 90000;

constexpr size_t MAX_COLORS = 24;
// how far a received color may be from a stored one, in raw attribute units
constexpr int XY_TOLERANCE = 200; // of 65536
constexpr int OTHER_TOLERANCE = 2; // hue and saturation of 254, or mireds

// 6500 K to 2000 K, for hubs that send whites as a color temperature
constexpr uint16_t MIN_MIREDS = 153;
constexpr uint16_t MAX_MIREDS = 500;

struct LightState
{
  uint8_t on;
  uint8_t level;
  uint16_t counter; // changes with every command, also if on and level do not
};

// Kept as the raw values of the hub instead of RGB: its presets can be so close
// together that a conversion makes them the same.
struct LampColor
{
  // ZigbeeColorMode, a and b are hue/saturation, X/Y or mireds/unused
  uint8_t mode;
  uint8_t plugin; // 0 if no plugin is assigned
  uint16_t a;
  uint16_t b;
  uint8_t rgb[3]; // only for the Web GUI
  uint8_t group; // 0 if not in a group, all colors of a group have the same plugin
};

class ColorLight : public ZigbeeColorDimmableLight
{
public:
  using ZigbeeColorDimmableLight::ZigbeeColorDimmableLight;

  bool readColor(LampColor &color)
  {
    color = {};
    color.mode = getLightColorMode();
    if (color.mode == ZIGBEE_COLOR_MODE_HUE_SATURATION)
    {
      uint8_t hue = 0;
      uint8_t saturation = 0;
      if (!read(EZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_HUE_ID, hue) ||
          !read(EZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_SATURATION_ID, saturation))
      {
        return false;
      }
      color.a = hue;
      color.b = saturation;
      setRgb(color, espHsvToRgbColor(hue, saturation, 255));
      return true;
    }
    if (color.mode == ZIGBEE_COLOR_MODE_TEMPERATURE)
    {
      color.a = getLightColorTemperature();
      setRgb(color, espCTToRgbColor(color.a));
      return true;
    }
    if (!read(EZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_X_ID, color.a) ||
        !read(EZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_Y_ID, color.b))
    {
      return false;
    }
    setRgb(color, getLightColor());
    return true;
  }

private:
  template <typename T> bool read(uint16_t attribute, T &value)
  {
    return getClusterAttribute(EZB_ZCL_CLUSTER_ID_COLOR_CONTROL,
                               EZB_ZCL_CLUSTER_SERVER,
                               attribute,
                               &value,
                               sizeof(value));
  }

  static void setRgb(LampColor &color, espRgbColor_t rgb)
  {
    color.rgb[0] = rgb.r;
    color.rgb[1] = rgb.g;
    color.rgb[2] = rgb.b;
  }
};

ColorLight light(ENDPOINT);

// single 32 bit value, so the Zigbee stack can hand it over without a lock
std::atomic<LightState> received{LightState{0, 255, 0}};
std::atomic<bool> joined{false};
std::atomic<bool> resetRequested{false};
std::atomic<bool> searchRequested{false};
std::atomic<bool> portalRequested{false};
std::atomic<bool> zigbeeRunning{false};
// whether on/off and brightness of the hub control the display
std::atomic<bool> followHub{true};
bool openPortal = false; // asked for with the BOOT button before this start

enum class LampStatus : uint8_t
{
  Starting,
  Portal,
  HubSearch,
  Connecting,
  Ready
};
std::atomic<LampStatus> lampStatus{LampStatus::Starting};

// one bit per LED, shown while the start is blocked
const uint16_t PORTAL_PICTURE[ROWS] = {0b0000000000000000,
                                       0b0000000000000000,
                                       0b0000111111110000,
                                       0b0011000000001100,
                                       0b0100000000000010,
                                       0b0000011111100000,
                                       0b0001100000011000,
                                       0b0010000000000100,
                                       0b0000001111000000,
                                       0b0000010000100000,
                                       0b0000000000000000,
                                       0b0000000110000000,
                                       0b0000000110000000,
                                       0b0000000000000000,
                                       0b0000000000000000,
                                       0b0000000000000000};
const uint16_t HUB_PICTURE[ROWS] = {0b0000000000000000,
                                    0b0000000110000000,
                                    0b0000001001000000,
                                    0b0000010000100000,
                                    0b0000100000010000,
                                    0b0001000000001000,
                                    0b0010000000000100,
                                    0b0111000000001110,
                                    0b0001000000001000,
                                    0b0001000110001000,
                                    0b0001001001001000,
                                    0b0001001001001000,
                                    0b0001001001001000,
                                    0b0001111111111000,
                                    0b0000000000000000,
                                    0b0000000000000000};
const uint16_t CONNECTING_PICTURE[ROWS] = {0,
                                           0,
                                           0,
                                           0,
                                           0,
                                           0,
                                           0,
                                           0b0011000110001100,
                                           0b0011000110001100,
                                           0,
                                           0,
                                           0,
                                           0,
                                           0,
                                           0,
                                           0};
bool zigbeePaused = false; // too many crashes
// what restarted the lamp the last time it was not on purpose, for the page
String lastCrash;

// used by the Zigbee and the web server task
std::mutex colorsMutex;
// every color seen since the start and all with a plugin or a group, oldest first
std::vector<LampColor> colors;
int currentColor = -1;

uint8_t toLevel(uint8_t brightness)
{
  return constrain(brightness, 1, 254);
}

uint8_t toBrightness(uint8_t level)
{
  return level >= 254 ? MAX_BRIGHTNESS : level;
}

bool isUnused(const LampColor &color)
{
  return color.plugin == 0 && color.group == 0;
}

bool sameColor(const LampColor &first, const LampColor &second)
{
  return first.mode == second.mode && first.a == second.a && first.b == second.b;
}

// index of the closest known color within the tolerance, -1 if there is none
int findColor(const LampColor &color)
{
  const int tolerance =
      color.mode == ZIGBEE_COLOR_MODE_CURRENT_X_Y ? XY_TOLERANCE : OTHER_TOLERANCE;
  int best = -1;
  int bestDistance = tolerance + 1;
  for (size_t i = 0; i < colors.size(); i++)
  {
    if (colors[i].mode != color.mode)
    {
      continue;
    }
    const int distance =
        std::max(abs((int)colors[i].a - color.a), abs((int)colors[i].b - color.b));
    if (distance < bestDistance)
    {
      best = i;
      bestDistance = distance;
    }
  }
  return best;
}

// call with colorsMutex locked
void dissolveSingleGroups()
{
  uint8_t members[MAX_COLORS + 2] = {};
  for (const LampColor &color : colors)
  {
    members[color.group]++;
  }
  for (LampColor &color : colors)
  {
    if (members[color.group] < 2)
    {
      color.group = 0;
    }
  }
}

void loadColors()
{
  LampColor stored[MAX_COLORS];
  Preferences preferences;
  // read-write creates the namespace on the first start
  preferences.begin("zigbee-colors");
  const size_t size = getStoredBytes(preferences, "colors", stored, sizeof(stored));
  preferences.end();
  std::lock_guard<std::mutex> guard(colorsMutex);
  colors.assign(stored, stored + size / sizeof(LampColor));
  for (LampColor &color : colors)
  {
    if (color.group > MAX_COLORS + 1)
    {
      color.group = 0;
    }
  }
}

// call with colorsMutex locked
void storeColors()
{
  LampColor stored[MAX_COLORS];
  size_t count = 0;
  for (const LampColor &color : colors)
  {
    if (!isUnused(color) && count < MAX_COLORS)
    {
      stored[count++] = color;
    }
  }
  Preferences preferences;
  preferences.begin("zigbee-colors");
  if (count > 0)
  {
    preferences.putBytes("colors", stored, count * sizeof(LampColor));
  }
  else
  {
    preferences.remove("colors");
  }
  preferences.end();
}

void showPlugin(uint8_t pluginId)
{
  // a manual pick stops the schedule or, with set times, holds it until the next one, like
  // the button and the Web GUI do
  if (Scheduler.isActive && !Scheduler.hold())
  {
    Scheduler.stop();
  }
  pluginManager.setActivePluginById(pluginId);
}

void handleColor(const LampColor &color)
{
  uint8_t plugin = 0;
  {
    std::lock_guard<std::mutex> guard(colorsMutex);
    int index = findColor(color);
    if (index < 0)
    {
      if (colors.size() >= MAX_COLORS)
      {
        const auto unused = std::find_if(colors.begin(), colors.end(), isUnused);
        if (unused != colors.end())
        {
          colors.erase(unused);
        }
      }
      if (colors.size() < MAX_COLORS)
      {
        colors.push_back(color);
        index = colors.size() - 1;
      }
    }
    currentColor = index;
    plugin = index >= 0 ? colors[index].plugin : 0;
  }
  Serial.printf(
      "[Zigbee] color mode %u: %u, %u, plugin %u\n", color.mode, color.a, color.b, plugin);
  if (plugin > 0)
  {
    showPlugin(plugin);
  }
}

// Callbacks run in the Zigbee stack task: only store, zigbeeTask() applies.
void storeState(bool on, uint8_t level)
{
  const uint16_t counter = received.load().counter + 1;
  received = LightState{on, level, counter};
}

// The hub decides how it sends a color, all variants are accepted.
void onRgb(bool on, uint8_t, uint8_t, uint8_t, uint8_t level)
{
  storeState(on, level);
}

void onHsv(bool on, uint8_t, uint8_t, uint8_t level)
{
  storeState(on, level);
}

void onTemperature(bool on, uint8_t level, uint16_t)
{
  storeState(on, level);
}

void setFlag(const char *key, uint8_t value)
{
  Preferences preferences;
  preferences.begin("zigbee-boot");
  preferences.putUChar(key, value);
  preferences.end();
}

uint8_t getFlag(const char *key, uint8_t fallback)
{
  Preferences preferences;
  preferences.begin("zigbee-boot");
  const uint8_t value = preferences.getUChar(key, fallback);
  preferences.end();
  return value;
}

void checkButton()
{
  static uint32_t pressedAt = 0;
  const uint32_t now = millis();
  if (digitalRead(BOOT_PIN) == LOW)
  {
    if (pressedAt == 0)
    {
      pressedAt = now;
    }
    else if (now - pressedAt > RESET_HOLD_MS)
    {
      resetRequested = true;
    }
    return;
  }
  if (pressedAt > 0 && now - pressedAt >= PORTAL_PRESS_MIN_MS &&
      now - pressedAt <= PORTAL_PRESS_MAX_MS && lampStatus != LampStatus::Portal)
  {
    portalRequested = true;
  }
  pressedAt = 0;
}

// forgets the WiFi and the hub, the colors stay
void resetConnections()
{
  Serial.println("[Zigbee] forgetting WiFi and hub");
  delay(500); // lets the web server answer
  // the chip starts in its download mode if BOOT is held during a reset
  while (digitalRead(BOOT_PIN) == LOW)
  {
    delay(20);
  }
  setFlag("wifi", 0);
  setFlag("portal", 0);
  setFlag("search", 1);
  setFlag("crashes", 0);
  WiFi.mode(WIFI_STA);
  esp_wifi_restore(); // clears the stored network
  if (zigbeeRunning)
  {
    Zigbee.factoryReset(); // restarts
  }
  Preferences preferences;
  preferences.begin("zigbee"); // the namespace of the Zigbee stack
  preferences.clear();
  preferences.end();
  ESP.restart();
}

void setStatusLed(bool on)
{
#ifdef LED_BUILTIN
  digitalWrite(LED_BUILTIN, on ? HIGH : LOW);
#endif
}

// what was asked for with the BOOT button or on the page, all of it restarts the lamp
void handleRequests()
{
  if (resetRequested)
  {
    resetConnections();
  }
  if (portalRequested)
  {
    Serial.println("[WiFi] setup portal requested");
    setFlag("portal", 1);
    delay(200);
    ESP.restart();
  }
  if (searchRequested)
  {
    setFlag("search", 1);
    setFlag("crashes", 0);
    delay(500); // lets the web server answer
    ESP.restart();
  }
}

void setLampStatus(LampStatus status)
{
  lampStatus = status;
  switch (status)
  {
  case LampStatus::Portal:
    Screen.showBeforeSetup(PORTAL_PICTURE);
    break;
  case LampStatus::HubSearch:
    Screen.showBeforeSetup(HUB_PICTURE);
    break;
  case LampStatus::Connecting:
    Screen.showBeforeSetup(CONNECTING_PICTURE);
    break;
  default:
    break;
  }
}

// The LED on the board: quick blinking while the setup portal is open, slow blinking
// while the lamp looks for its hub, a short flash every two seconds without WiFi.
void updateStatusLed()
{
  const uint32_t now = millis();
  const LampStatus status = lampStatus;
  if (status == LampStatus::Portal)
  {
    setStatusLed((now / 125) % 2);
  }
  else if (status == LampStatus::HubSearch ||
           (status == LampStatus::Ready && zigbeeRunning && !joined))
  {
    setStatusLed((now / 500) % 2);
  }
  else if (status == LampStatus::Connecting ||
           (status == LampStatus::Ready && WiFi.status() != WL_CONNECTED))
  {
    setStatusLed(now % 2000 < 100);
  }
  else
  {
    setStatusLed(false);
  }
}

// Works while the start is blocked, for example by the setup portal
void statusTask(void *)
{
  for (;;)
  {
    checkButton();
    updateStatusLed();
    // everywhere else the blocked code or zigbeeTask() handles them
    if (lampStatus == LampStatus::Portal)
    {
      handleRequests();
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// lets the 802.15.4 radio and WiFi share the antenna
void shareAntenna()
{
  static bool sharing = false;
  if (!sharing && zigbeeRunning)
  {
    sharing = esp_coex_wifi_i154_enable() == ESP_OK;
  }
}

bool isCrash(esp_reset_reason_t reason)
{
  switch (reason)
  {
  case ESP_RST_PANIC:
  case ESP_RST_INT_WDT:
  case ESP_RST_TASK_WDT:
  case ESP_RST_WDT:
  case ESP_RST_BROWNOUT:
  case ESP_RST_PWR_GLITCH:
  case ESP_RST_CPU_LOCKUP:
    return true;
  default:
    return false;
  }
}

const char *crashName(uint8_t reason)
{
  switch (reason)
  {
  case ESP_RST_PANIC:
    return "firmware crash";
  case ESP_RST_BROWNOUT:
  case ESP_RST_PWR_GLITCH:
    return "supply voltage too low";
  default:
    return "firmware hung";
  }
}

// returns how often the lamp crashed in a row
uint8_t checkCrashes()
{
  const esp_reset_reason_t reason = esp_reset_reason();
  uint8_t crashes = getFlag("crashes", 0);
  if (isCrash(reason))
  {
    crashes = min(crashes + 1, 200);
    setFlag("crashes", crashes);
    setFlag("reason", reason);
  }
  else if (reason == ESP_RST_POWERON && crashes > 0)
  {
    crashes = 0;
    setFlag("crashes", 0);
  }

  const uint8_t lastReason = getFlag("reason", 0);
  if (lastReason > 0)
  {
    lastCrash = String(crashName(lastReason)) + " (code " + lastReason;
    std::unique_ptr<esp_core_dump_summary_t> summary(new esp_core_dump_summary_t());
    if (lastReason != ESP_RST_BROWNOUT && esp_core_dump_get_summary(summary.get()) == ESP_OK)
    {
      char details[80];
      snprintf(details,
               sizeof(details),
               ", task %.16s, pc %08lx, ra %08lx, cause %lx",
               summary->exc_task,
               (unsigned long)summary->exc_pc,
               (unsigned long)summary->ex_info.ra,
               (unsigned long)summary->ex_info.mcause);
      lastCrash += details;
    }
    lastCrash += ")";
    Serial.printf("[Zigbee] last crash: %s, %u in a row\n", lastCrash.c_str(), crashes);
  }
  return crashes;
}

// true if the lamp is in a network after at most the given time
bool waitForNetwork(uint32_t timeout)
{
  const uint32_t start = millis();
  while (millis() - start < timeout)
  {
    joined = Zigbee.connected();
    if (joined)
    {
      return true;
    }
    handleRequests();
    delay(20);
  }
  return false;
}

void zigbeeTask(void *)
{
  LightState applied = received;
  LampColor lastColor = {};
  if (zigbeeRunning)
  {
    light.readColor(lastColor);
  }
  bool stable = false;
  bool settling = false;
  bool brightnessPending = false;
  uint32_t changedAt = 0;

  for (;;)
  {
    const uint32_t now = millis();
    handleRequests();
    if (!stable && now > STABLE_MS)
    {
      stable = true;
      if (!zigbeePaused && getFlag("crashes", 0) > 0)
      {
        setFlag("crashes", 0);
      }
    }
    if (!zigbeeRunning)
    {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    joined = Zigbee.connected();
    if (WiFi.status() == WL_CONNECTED)
    {
      shareAntenna();
    }

    const LightState state = received;
    if (state.counter != applied.counter)
    {
      if (followHub && state.on != applied.on)
      {
        Screen.setPower(state.on);
      }
      // hubs may fade to zero before switching off, that is no new brightness
      if (followHub && state.on && state.level > 0 &&
          state.level != toLevel(Screen.getBaseBrightness()))
      {
        // the screen task applies it together with the scheduled brightness
        Screen.setBaseBrightness(toBrightness(state.level));
        brightnessPending = true;
      }
      applied = state;
      changedAt = now;
      settling = true;
    }

    if (settling && now - changedAt > SETTLE_MS)
    {
      settling = false;
      LampColor color;
      if (light.readColor(color) && !sameColor(color, lastColor))
      {
        lastColor = color;
        handleColor(color);
      }
      sendInfo();
    }
    if (brightnessPending && now - changedAt > BRIGHTNESS_STORE_MS)
    {
      brightnessPending = false;
      Preferences preferences;
      preferences.begin("led-wall");
      preferences.putUInt("brightness", Screen.getBaseBrightness());
      preferences.end();
    }

    // report changes made with the Web GUI, MQTT or the button to the hub; the
    // setters do nothing if the value is the same. If the lamp does not follow the
    // hub, this also takes back what the hub just set, so its app shows the real state.
    if (joined && now - changedAt > BRIGHTNESS_STORE_MS)
    {
      light.setLightState(Screen.isPowered());
      light.setLightLevel(toLevel(Screen.getBaseBrightness()));
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void handleGetZigbee(AsyncWebServerRequest *request)
{
  const LightState state = received;
  JsonDocument doc;
  doc["joined"] = joined.load();
  doc["running"] = zigbeeRunning.load();
  doc["paused"] = zigbeePaused;
  doc["follow"] = followHub.load();
  doc["signalKhz"] = Screen.getSignalSpeed();
  doc["signalStrength"] = Screen.getSignalStrength();
  doc["signalTogether"] = Screen.isSwitchingTogether();
  doc["crash"] = lastCrash;
  doc["on"] = state.on != 0;
  doc["level"] = state.level;
  JsonArray list = doc["colors"].to<JsonArray>();
  {
    std::lock_guard<std::mutex> guard(colorsMutex);
    doc["current"] = currentColor;
    for (const LampColor &color : colors)
    {
      JsonObject entry = list.add<JsonObject>();
      entry["mode"] = color.mode;
      entry["a"] = color.a;
      entry["b"] = color.b;
      entry["plugin"] = color.plugin;
      entry["group"] = color.group;
      JsonArray rgb = entry["rgb"].to<JsonArray>();
      for (uint8_t channel : color.rgb)
      {
        rgb.add(channel);
      }
    }
  }
  String output;
  serializeJson(doc, output);
  request->send(200, "application/json", output);
}

// assigns a plugin to a color that was received before and to its group, plugin 0
// removes it
void handleSetColor(AsyncWebServerRequest *request)
{
  const int pluginId = request->arg("plugin").toInt();
  LampColor wanted = {};
  wanted.mode = request->arg("mode").toInt();
  wanted.a = request->arg("a").toInt();
  wanted.b = request->arg("b").toInt();

  bool show = false;
  bool found = false;
  if (pluginId >= 0 && pluginId <= (int)pluginManager.getNumPlugins())
  {
    std::lock_guard<std::mutex> guard(colorsMutex);
    for (size_t i = 0; i < colors.size(); i++)
    {
      if (sameColor(colors[i], wanted))
      {
        found = true;
        const uint8_t group = colors[i].group;
        for (size_t j = 0; j < colors.size(); j++)
        {
          if (j == i || (group > 0 && colors[j].group == group))
          {
            colors[j].plugin = pluginId;
            show = show || (pluginId > 0 && (int)j == currentColor);
          }
        }
        storeColors();
        break;
      }
    }
  }
  if (!found)
  {
    sendJsonError(request, 422, "Unknown color or plugin");
    return;
  }
  if (show)
  {
    showPlugin(pluginId);
  }
  sendJsonSuccess(request, "Color saved");
}

enum class ColorAction : uint8_t
{
  Group,
  Ungroup,
  Remove
};

// Applies the action to the listed colors, written as mode-a-b and separated by commas.
// Returns false without a change if one is unknown or there is nothing to group.
// Call with colorsMutex locked.
bool changeColors(const char *list, ColorAction action)
{
  std::vector<bool> chosen(colors.size(), false);
  size_t count = 0;
  while (list && *list)
  {
    unsigned mode = 0;
    unsigned a = 0;
    unsigned b = 0;
    if (sscanf(list, "%u-%u-%u", &mode, &a, &b) != 3)
    {
      return false;
    }
    LampColor wanted = {};
    wanted.mode = mode;
    wanted.a = a;
    wanted.b = b;
    const auto color =
        std::find_if(colors.begin(), colors.end(), [&wanted](const LampColor &c) {
          return sameColor(c, wanted);
        });
    if (color == colors.end())
    {
      return false;
    }
    const size_t index = color - colors.begin();
    count += !chosen[index];
    chosen[index] = true;
    list = strchr(list, ',');
    if (list)
    {
      list++;
    }
  }
  if (count < (action == ColorAction::Group ? 2 : 1))
  {
    return false;
  }

  uint8_t group = 0;
  uint8_t plugin = 0;
  if (action == ColorAction::Group)
  {
    // one more number than colors, so one is always free
    bool used[MAX_COLORS + 2] = {};
    for (const LampColor &color : colors)
    {
      used[color.group] = true;
    }
    for (group = 1; used[group]; group++)
    {
    }
    // what the lamp shows for the current color stays, otherwise the oldest one wins
    for (size_t i = 0; i < colors.size(); i++)
    {
      if (chosen[i] && colors[i].plugin > 0 && (plugin == 0 || (int)i == currentColor))
      {
        plugin = colors[i].plugin;
      }
    }
  }

  // backwards, so removing one does not move those still to come
  for (int i = (int)colors.size() - 1; i >= 0; i--)
  {
    if (!chosen[i])
    {
      continue;
    }
    if (action == ColorAction::Remove)
    {
      colors.erase(colors.begin() + i);
      if (currentColor == i)
      {
        currentColor = -1;
      }
      else if (currentColor > i)
      {
        currentColor--;
      }
      continue;
    }
    colors[i].group = group;
    if (action == ColorAction::Group)
    {
      colors[i].plugin = plugin;
    }
  }
  dissolveSingleGroups();
  storeColors();
  return true;
}

void handleChangeColors(AsyncWebServerRequest *request, ColorAction action)
{
  const String list = request->arg("colors");
  bool changed = false;
  uint8_t plugin = 0;
  {
    std::lock_guard<std::mutex> guard(colorsMutex);
    const uint8_t before = currentColor >= 0 ? colors[currentColor].plugin : 0;
    changed = changeColors(list.c_str(), action);
    if (changed && currentColor >= 0 && colors[currentColor].plugin != before)
    {
      plugin = colors[currentColor].plugin;
    }
  }
  if (!changed)
  {
    sendJsonError(request, 422, "Unknown colors");
    return;
  }
  // the current color got the plugin of its new group
  if (plugin > 0)
  {
    showPlugin(plugin);
  }
  sendJsonSuccess(request, "Colors saved");
}
} // namespace

void initZigbeeWeb(AsyncWebServer &server)
{
  loadColors();
  followHub = getFlag("follow", 1) > 0;
  server.on("/zigbee", HTTP_GET, [](AsyncWebServerRequest *request) {
    // the page is part of the Web GUI, this keeps the old address working
    request->redirect("/#/zigbee");
  });
  server.on("/api/zigbee/reset", HTTP_POST, [](AsyncWebServerRequest *request) {
    sendJsonSuccess(request, "Forgetting WiFi and hub");
    resetRequested = true;
  });
  server.on("/api/zigbee/search", HTTP_POST, [](AsyncWebServerRequest *request) {
    sendJsonSuccess(request, "Restarting to look for a hub");
    searchRequested = true;
  });
  server.on("/api/zigbee/group", HTTP_POST, [](AsyncWebServerRequest *request) {
    handleChangeColors(request, ColorAction::Group);
  });
  server.on("/api/zigbee/ungroup", HTTP_POST, [](AsyncWebServerRequest *request) {
    handleChangeColors(request, ColorAction::Ungroup);
  });
  server.on("/api/zigbee/remove", HTTP_POST, [](AsyncWebServerRequest *request) {
    handleChangeColors(request, ColorAction::Remove);
  });
  server.on("/api/zigbee/follow", HTTP_PATCH, [](AsyncWebServerRequest *request) {
    const String enabled = request->arg("enabled");
    if (enabled != "0" && enabled != "1")
    {
      sendJsonError(request, 422, "enabled must be 0 or 1");
      return;
    }
    followHub = enabled == "1";
    setFlag("follow", followHub);
    sendJsonSuccess(request, "Saved");
  });
  server.on("/api/zigbee/signal", HTTP_PATCH, [](AsyncWebServerRequest *request) {
    if (!request->hasArg("khz") || !request->hasArg("strength") ||
        !Screen.setSignal(request->arg("khz").toInt(),
                          request->arg("strength").toInt(),
                          request->arg("together") == "1",
                          true))
    {
      sendJsonError(request, 422, "Unknown speed or strength");
      return;
    }
    sendJsonSuccess(request, "Panel signal saved");
  });
  server.on("/api/zigbee", HTTP_GET, handleGetZigbee);
  server.on("/api/zigbee", HTTP_PATCH, handleSetColor);
}

bool isWiFiKnown()
{
  return getFlag("wifi", 0) > 0;
}

void setWiFiKnown(bool known)
{
  if (isWiFiKnown() != known)
  {
    setFlag("wifi", known);
  }
}

void startZigbee()
{
  pinMode(BOOT_PIN, INPUT_PULLUP);
#ifdef LED_BUILTIN
  pinMode(LED_BUILTIN, OUTPUT);
#endif

  const uint8_t crashes = checkCrashes();
  if (crashes > 0)
  {
    // tells the reason without a computer: ESP_RST_* as slow blinks
    for (int i = getFlag("reason", 0); i > 0; i--)
    {
      setStatusLed(true);
      delay(250);
      setStatusLed(false);
      delay(450);
    }
    delay(1500);
  }
  xTaskCreate(statusTask, "statusTask", 4096, NULL, 2, NULL);

  openPortal = getFlag("portal", 0) > 0;
  if (openPortal)
  {
    setFlag("portal", 0);
  }

  zigbeePaused = crashes >= MAX_CRASHES;
  const bool wasJoined = getFlag("joined", 0) > 0;
  // a lamp without a hub looks for one after every power-up
  const bool search = getFlag("search", 1) > 0 || esp_reset_reason() == ESP_RST_POWERON;
  // the setup portal comes first, it restarts the lamp when it is done
  if (zigbeePaused || openPortal || !isWiFiKnown() || (!wasJoined && !search))
  {
    return;
  }

  setLampStatus(LampStatus::HubSearch);
  // mains powered: keep listening, so commands arrive without a poll delay
  Zigbee.setRxOnWhenIdle(true);
  if (Zigbee.role(ZIGBEE_END_DEVICE))
  {
    light.setManufacturerAndModel("DIY", "OBEGRANSAD");
    light.setLightColorCapabilities(ZIGBEE_COLOR_CAPABILITY_X_Y |
                                    ZIGBEE_COLOR_CAPABILITY_HUE_SATURATION |
                                    ZIGBEE_COLOR_CAPABILITY_COLOR_TEMP);
    light.setLightColorTemperatureRange(MIN_MIREDS, MAX_MIREDS);
    light.onLightChangeRgb(onRgb);
    light.onLightChangeHsv(onHsv);
    light.onLightChangeTemp(onTemperature);
    zigbeeRunning = Zigbee.addEndpoint(&light) && Zigbee.begin();
  }
  if (!zigbeeRunning)
  {
    // the lamp itself keeps working over WiFi
    Serial.println("[Zigbee] could not start");
    return;
  }

  esp_zigbee_lock_acquire(portMAX_DELAY);
  const bool isNew = ezb_bdb_is_factory_new();
  esp_zigbee_lock_release();
  if (!isNew)
  {
    // keeps trying next to WiFi if the hub is off, on its known channel only
    waitForNetwork(REJOIN_MS);
    return;
  }

  Serial.println("[Zigbee] looking for a hub");
  const bool found = waitForNetwork(PAIRING_MS);
  setFlag("joined", found);
  setFlag("search", 0);
  if (!found)
  {
    // a clean start without Zigbee, the search would disturb WiFi
    Serial.println("[Zigbee] no hub found");
    ESP.restart();
  }
  Serial.println("[Zigbee] joined");
  delay(INTERVIEW_MS);
}

bool connectKnownWiFi()
{
  if (openPortal || !isWiFiKnown())
  {
    return false;
  }
  setLampStatus(LampStatus::Connecting);

  // the reason is the only hint why a WiFi does not work
  WiFi.onEvent(
      [](arduino_event_id_t, arduino_event_info_t info) {
        const uint8_t reason = info.wifi_sta_disconnected.reason;
        if (reason == WIFI_REASON_ASSOC_LEAVE) // on purpose
        {
          return;
        }
        Serial.printf("[WiFi] not connected: %s (%u), signal %d dBm\n",
                      WiFi.STA.disconnectReasonName((wifi_err_reason_t)reason),
                      reason,
                      info.wifi_sta_disconnected.rssi);
      },
      ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  // one attempt at a time, a second one next to it is refused by the driver
  WiFi.setAutoReconnect(false);
  wifi_config_t stored = {};
  if (!WiFi.mode(WIFI_STA) || esp_wifi_get_config(WIFI_IF_STA, &stored) != ESP_OK ||
      stored.sta.ssid[0] == 0)
  {
    Serial.println("[WiFi] no stored network");
    return false;
  }
  stored.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  stored.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
  stored.sta.bssid_set = false;
  stored.sta.channel = 0;
  esp_wifi_set_config(WIFI_IF_STA, &stored);

  constexpr uint8_t LEGACY = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N;
  for (int attempt = 1; attempt <= CONNECT_ATTEMPTS; attempt++)
  {
    // some routers do not get along with WiFi 6 devices, go without it if it fails
    const bool legacy = attempt > CONNECT_ATTEMPTS / 2;
    esp_wifi_set_protocol(WIFI_IF_STA, legacy ? LEGACY : LEGACY | WIFI_PROTOCOL_11AX);
    if (legacy)
    {
      shareAntenna();
    }
    Serial.printf("[WiFi] connecting, attempt %d of %d\n", attempt, CONNECT_ATTEMPTS);
    WiFi.STA.connect();
    const uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < CONNECT_MS)
    {
      handleRequests();
      delay(20);
    }
    if (WiFi.status() == WL_CONNECTED)
    {
      Serial.printf("[WiFi] connected, %s, signal %d dBm\n",
                    WiFi.localIP().toString().c_str(),
                    WiFi.RSSI());
      WiFi.setAutoReconnect(true);
      return true;
    }
    WiFi.disconnect();
    delay(300);
  }

  if (!zigbeeRunning)
  {
    return false;
  }
  Serial.println("[WiFi] going on without, press BOOT to open the setup portal");
  WiFi.setAutoReconnect(true);
  WiFi.STA.connect();
  return true;
}

void showPortalStatus()
{
  setLampStatus(LampStatus::Portal);
}

void finishWiFiSetup()
{
  setWiFiKnown(true);
  setFlag("search", 1);
}

void startZigbeeTask()
{
  lampStatus = LampStatus::Ready;
  xTaskCreate(zigbeeTask, "zigbeeTask", 8192, NULL, 1, NULL);
}

#endif
