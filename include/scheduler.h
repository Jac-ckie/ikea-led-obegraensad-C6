#pragma once

#include "PluginManager.h"
#include <Arduino.h>
#include <vector>

#ifdef ESP32
#include <mutex>
#endif

struct ScheduleItem
{
  int pluginId;
  unsigned long duration; // Duration in milliseconds
};

// Switches to a plugin at a time of day, until the next set time
struct ScheduleTime
{
  int pluginId; // Or PluginScheduler::ROTATION
  uint16_t minute; // Since midnight, local time
};

class PluginScheduler
{
private:
  PluginScheduler() = default;
  unsigned long lastSwitch = 0;
  size_t currentIndex = 0;

  bool needsPersist = false;
  unsigned long lastPersistRequest = 0;
  static constexpr unsigned long PERSIST_DELAY_MS = 2000;

  // Written by the web server task, read by the screen task and sendInfo()
  std::vector<ScheduleItem> schedule;
  std::vector<ScheduleTime> times; // Sorted by minute
  int currentTime = -1;            // Index in times, -1 until the clock is set
  long currentTimeDay = 0;         // Day it began, tells a single set time apart from day to day
  bool held = false;               // A plugin picked by hand stays until the next set time
  unsigned long lastTimeCheck = 0;
#ifdef ESP32
  mutable std::recursive_mutex scheduleMutex;
#endif

public:
  static PluginScheduler &getInstance();

  PluginScheduler(const PluginScheduler &) = delete;
  PluginScheduler &operator=(const PluginScheduler &) = delete;

  // Plugin id of a set time that starts the rotation instead of one plugin
  static constexpr int ROTATION = 0;

  bool isActive = false;

  void writeToJson(JsonObject object) const;
  bool hasSchedule() const;

  void clearSchedule(bool emptyStorage = false);
  void start();
  void stop();
  // Call when a plugin is picked by hand. With set times the schedule keeps running and
  // continues at the next one. Returns false if there are none: the caller stops it.
  bool hold();
  bool isHeld() const
  {
    return held;
  }
  void update();
  void init();
  bool setScheduleByJSONString(String scheduleJson);

private:
  bool parseSchedule(const String &scheduleJson);
  void showPlugin(int pluginId);
  // The next ones need the lock and return the plugin to show, -1 for no change
  int startRotation();
  int nextPlugin();
  int checkTimes();
  void requestPersist();
  void checkAndPersist();
};

extern PluginScheduler &Scheduler;
