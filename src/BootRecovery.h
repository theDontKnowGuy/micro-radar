#pragma once

// Detects repeated resets during the first few seconds of boot and latches the
// radar into its setup hotspot. The state lives in NVS rather than RTC memory
// so deliberate power cycling works as well as pressing reset.
namespace BootRecovery {

constexpr unsigned long StableBootMs = 10000;
constexpr unsigned int RapidRebootsBeforeSetup = 3;

// Arms this boot and returns true when three preceding boots were interrupted
// before StableBootMs elapsed, or when recovery was already latched.
[[nodiscard]] bool Begin();

// Controlled firmware restarts are not evidence of a boot loop. Call this
// immediately before ESP.restart(). It deliberately leaves a recovery latch
// alone; only saving usable Wi-Fi settings resolves recovery.
void PrepareForIntentionalRestart();

// Clears the recovery latch and rapid-boot bookkeeping when a setup action has
// made forced recovery redundant: Wi-Fi was saved, forgotten, or factory reset.
void ClearRecovery();

}
