#include "BootRecovery.h"

#include <Arduino.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace BootRecovery {
namespace {

constexpr const char* Namespace = "boot-recovery";
constexpr const char* PendingKey = "boot-pending";
constexpr const char* CountKey = "rapid-count";
constexpr const char* ForceSetupKey = "force-setup";

void ClearRapidBootState(bool clearRecoveryLatch)
{
  Preferences prefs;
  if (!prefs.begin(Namespace, false)) {
    Serial.println("[WARN] Could not open boot recovery storage");
    return;
  }

  prefs.putBool(PendingKey, false);
  prefs.putUChar(CountKey, 0);
  if (clearRecoveryLatch)
    prefs.putBool(ForceSetupKey, false);
  prefs.end();
}

void MarkStableTask(void*)
{
  vTaskDelay(pdMS_TO_TICKS(StableBootMs));
  ClearRapidBootState(false);
  vTaskDelete(nullptr);
}

}

bool Begin()
{
  Preferences prefs;
  if (!prefs.begin(Namespace, false)) {
    Serial.println("[WARN] Could not open boot recovery storage; continuing normally");
    return false;
  }

  if (prefs.getBool(ForceSetupKey, false)) {
    prefs.end();
    Serial.println("Boot recovery is latched - starting setup hotspot");
    return true;
  }

  const bool previousBootPending = prefs.getBool(PendingKey, false);
  unsigned int rapidReboots = prefs.getUChar(CountKey, 0);
  if (previousBootPending && rapidReboots < RapidRebootsBeforeSetup)
    ++rapidReboots;
  else if (!previousBootPending)
    rapidReboots = 0;

  if (rapidReboots >= RapidRebootsBeforeSetup) {
    prefs.putBool(PendingKey, false);
    prefs.putUChar(CountKey, 0);
    prefs.putBool(ForceSetupKey, true);
    prefs.end();
    Serial.printf("Detected %u rapid reboots - starting setup hotspot\n",
                  RapidRebootsBeforeSetup);
    return true;
  }

  prefs.putUChar(CountKey, static_cast<uint8_t>(rapidReboots));
  prefs.putBool(PendingKey, true);
  prefs.end();

  Serial.printf("Rapid reboot count: %u/%u\n",
                rapidReboots, RapidRebootsBeforeSetup);

  // setup() can remain in several blocking screens, so a one-shot worker is
  // more reliable than expecting loop() to clear the marker at ten seconds.
  if (xTaskCreate(MarkStableTask, "boot-stable", 2048, nullptr, 1, nullptr) != pdPASS)
    Serial.println("[WARN] Could not start the boot recovery stability timer");

  return false;
}

void PrepareForIntentionalRestart()
{
  ClearRapidBootState(false);
}

void ClearRecovery()
{
  ClearRapidBootState(true);
  Serial.println("Boot recovery state cleared");
}

}
