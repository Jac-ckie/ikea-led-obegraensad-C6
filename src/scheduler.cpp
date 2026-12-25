#include "scheduler.h"
#include "brightness_schedule.h"
#include "timing.h"
#include "websocket.h"
#include <algorithm>

#ifdef ESP32
#define LOCK_SCHEDULE() std::lock_guard<std::recursive_mutex> scheduleLock(scheduleMutex)
#else
#define LOCK_SCHEDULE()
#endif

static constexpr unsigned long TIME_CHECK_MS = 500;

PluginScheduler &PluginScheduler::getInstance()
{
  static PluginScheduler instance;
  return instance;
}

void PluginScheduler::writeToJson(JsonObject object) const
{
  LOCK_SCHEDULE();
  object["scheduleActive"] = isActive;
  object["scheduleHeld"] = held;
  // the set time in effect, null if there is none or the clock is not set yet
  if (isActive && currentTime >= 0)
  {
    object["scheduleTime"] = BrightnessSchedule::formatTime(times[currentTime].minute);
  }
  else
  {
    object["scheduleTime"] = nullptr;
  }

  JsonArray array = object["schedule"].to<JsonArray>();
  for (const ScheduleItem &item : schedule)
  {
    JsonObject entry = array.add<JsonObject>();
    entry["pluginId"] = item.pluginId;
    entry["duration"] = item.duration / 1000; // Convert milliseconds to seconds
  }
  for (const ScheduleTime &item : times)
  {
    JsonObject entry = array.add<JsonObject>();
    entry["pluginId"] = item.pluginId;
    entry["time"] = BrightnessSchedule::formatTime(item.minute);
  }
}

bool PluginScheduler::hasSchedule() const
{
  LOCK_SCHEDULE();
  return !schedule.empty() || !times.empty();
}

void PluginScheduler::clearSchedule(bool emptyStorage)
{
  LOCK_SCHEDULE();
  currentIndex = 0;
  currentTime = -1;
  held = false;
  isActive = false;
  if (emptyStorage)
  {
    schedule.clear();
    times.clear();
  }
#ifdef ENABLE_STORAGE
  if (emptyStorage)
  {
    storage.begin("led-wall");
    storage.putString("schedule", "");
    storage.putInt("scheduleactive", 0);
    storage.end();
  }
#endif
}

void PluginScheduler::start()
{
  int pluginId = -1;
  {
    LOCK_SCHEDULE();
    if (!hasSchedule())
    {
      return;
    }
    currentTime = -1;
    held = false;
    isActive = true;
    requestPersist();
    pluginId = times.empty() ? startRotation() : checkTimes();
  }
  showPlugin(pluginId);
}

void PluginScheduler::stop()
{
  LOCK_SCHEDULE();
  isActive = false;
  held = false;
  currentTime = -1;
  requestPersist();
}

bool PluginScheduler::hold()
{
  LOCK_SCHEDULE();
  if (!isActive || times.empty())
  {
    return false;
  }
  held = true;
  return true;
}

void PluginScheduler::requestPersist()
{
  needsPersist = true;
  lastPersistRequest = millis();
}

void PluginScheduler::checkAndPersist()
{
#ifdef ENABLE_STORAGE
  if (needsPersist && (millis() - lastPersistRequest >= PERSIST_DELAY_MS))
  {
    storage.begin("led-wall", false);
    storage.putInt("scheduleactive", isActive ? 1 : 0);
    storage.end();
    needsPersist = false;
  }
#else
  needsPersist = false;
#endif
}

void PluginScheduler::update()
{
  checkAndPersist();

  int pluginId;
  {
    LOCK_SCHEDULE();
    pluginId = nextPlugin();
  }
  showPlugin(pluginId);
}

// Outside of the lock: a switch takes the locks of the plugins and the websocket, whose
// owners may be waiting for the schedule.
void PluginScheduler::showPlugin(int pluginId)
{
  if (pluginId < 0)
    return;

  pluginManager.setActivePluginById(pluginId);
#ifdef ENABLE_SERVER
  sendInfo();
#endif
}

int PluginScheduler::startRotation()
{
  currentIndex = 0;
  lastSwitch = millis();
  return schedule.empty() ? -1 : schedule[0].pluginId;
}

// Returns the plugin to switch to, -1 to stay
int PluginScheduler::nextPlugin()
{
  if (!isActive)
    return -1;

  const unsigned long now = millis();
  if (!times.empty())
  {
    if (now - lastTimeCheck >= TIME_CHECK_MS)
    {
      lastTimeCheck = now;
      const int pluginId = checkTimes();
      if (pluginId >= 0)
        return pluginId;
    }
    if (held || currentTime < 0 || times[currentTime].pluginId != ROTATION)
      return -1;
  }

  if (!schedule.empty() && now - lastSwitch >= schedule[currentIndex].duration)
  {
    currentIndex = (currentIndex + 1) % schedule.size();
    lastSwitch = now;
    return schedule[currentIndex].pluginId;
  }
  return -1;
}

// Follows the clock instead of waiting for the exact minute, so the right plugin also
// shows after a reboot, a late time sync or a plugin that blocked for a while.
int PluginScheduler::checkTimes()
{
  struct tm now;
  if (!getSyncedLocalTime(now))
    return -1;

  const uint16_t minute = now.tm_hour * 60 + now.tm_min;
  long day = now.tm_year * 365L + (now.tm_year - 1) / 4 + now.tm_yday;
  int index = -1;
  while (index + 1 < (int)times.size() && times[index + 1].minute <= minute)
  {
    index++;
  }
  if (index < 0)
  {
    // before the first set time the last one of yesterday still counts
    index = times.size() - 1;
    day--;
  }

  if (index == currentTime && day == currentTimeDay)
    return -1;

  currentTime = index;
  currentTimeDay = day;
  held = false;
  return times[index].pluginId == ROTATION ? startRotation() : times[index].pluginId;
}

void PluginScheduler::init()
{
#ifdef ENABLE_STORAGE
  storage.begin("led-wall", true);
  const bool storedActive = storage.getInt("scheduleactive", 0) == 1;
  const String stored = getStoredString(storage, "schedule");
  storage.end();

  if (!parseSchedule(stored) || !storedActive)
  {
    return;
  }
  isActive = true;
  // set times wait in update() for the clock, until then the startup plugin shows
  if (times.empty())
  {
    showPlugin(startRotation());
  }
#endif
}

// Entries have a "duration" in seconds (a step of the rotation) or a "time" as "HH:MM".
// Leaves the current schedule alone and returns false if the new one is not valid.
bool PluginScheduler::parseSchedule(const String &scheduleJson)
{
  JsonDocument doc;
  if (scheduleJson.length() == 0 || deserializeJson(doc, scheduleJson))
  {
    return false;
  }

  std::vector<ScheduleItem> newSchedule;
  std::vector<ScheduleTime> newTimes;
  bool needsRotation = false;
  for (JsonObjectConst item : doc.as<JsonArrayConst>())
  {
    if (!item["pluginId"].is<int>())
    {
      continue;
    }
    const int pluginId = item["pluginId"].as<int>();
    if (!item["time"].isNull())
    {
      uint16_t minute;
      if (!BrightnessSchedule::parseTime(item["time"].as<String>(), minute))
      {
        return false;
      }
      const auto position =
          std::find_if(newTimes.begin(), newTimes.end(), [minute](const ScheduleTime &other) {
            return other.minute >= minute;
          });
      if (position != newTimes.end() && position->minute == minute)
      {
        return false;
      }
      newTimes.insert(position, {pluginId, minute});
      needsRotation |= pluginId == ROTATION;
    }
    else if (item["duration"].is<unsigned long>())
    {
      newSchedule.push_back({pluginId, item["duration"].as<unsigned long>() * 1000});
    }
  }
  if (needsRotation && newSchedule.empty())
  {
    return false;
  }

  LOCK_SCHEDULE();
  clearSchedule();
  schedule.swap(newSchedule);
  times.swap(newTimes);
  return true;
}

bool PluginScheduler::setScheduleByJSONString(String scheduleJson)
{
  LOCK_SCHEDULE();
  if (!parseSchedule(scheduleJson))
  {
    return false;
  }

#ifdef ENABLE_STORAGE
  storage.begin("led-wall");
  storage.putString("schedule", scheduleJson);
  storage.putInt("scheduleactive", 0);
  storage.end();
#endif
  return true;
}

PluginScheduler &Scheduler = PluginScheduler::getInstance();
