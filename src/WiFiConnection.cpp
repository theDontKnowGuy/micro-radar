#include "WiFiConnection.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>

#include "BootRecovery.h"
#include "ConfigurationWebServer.h"
#include "Diagnostics.h"
#include "FirmwareUpdater.h"
#include "ui/StatusScreen.h"
#include "ui/WifiSetupQr.h"

// Optional hard-coded Wi-Fi credentials. Leave both blank to skip pre-baking them and use the setup hotspot instead.
const char* preconfiguredWifiSsid = "";
const char* preconfiguredWifiPassword = "";

namespace WiFiConnection {
namespace {

// Found by BeginJoin and waited on by everything after it, which is why they
// outlive the call that reads them.
String storedSsid;
String storedPassword;
unsigned long lastHealthCheck = 0;
unsigned long lastReconnectAttempt = 0;
unsigned int dnsFailures = 0;

constexpr unsigned long HEALTH_CHECK_INTERVAL_MS = 30000;
constexpr unsigned long RECONNECT_INTERVAL_MS = 10000;
constexpr unsigned int DNS_FAILURES_BEFORE_RESTART = 3;

// How often the setup hotspot tries its saved network again, and how long each
// try gets. Slower while someone is connected to the hotspot.
constexpr unsigned long PORTAL_RETRY_MS = 60UL * 1000UL;
constexpr unsigned long PORTAL_RETRY_WITH_CLIENT_MS = 5UL * 60UL * 1000UL;
constexpr unsigned long PORTAL_ATTEMPT_MS = 12UL * 1000UL;

void RestartStationStack()
{
  Serial.println("Wi-Fi stack is wedged - restarting station interface");
  Diagnostics::Event("wifi", "station stack wedged; restarting STA interface");

  wifi_config_t config = {};
  if (esp_wifi_get_config(WIFI_IF_STA, &config) == ESP_OK && config.sta.ssid[0] != '\0') {
    const String ssid = reinterpret_cast<const char*>(config.sta.ssid);
    const String password = reinterpret_cast<const char*>(config.sta.password);

    WiFi.disconnect(true);
    delay(100);
    WiFi.mode(WIFI_OFF);
    delay(100);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.setSleep(false);
    WiFi.begin(ssid.c_str(), password.c_str());
    return;
  }

  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_OFF);
  delay(100);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin();
}

void SecureWipe(void* data, size_t length)
{
  volatile uint8_t* bytes = static_cast<volatile uint8_t*>(data);
  while (length-- > 0)
    *bytes++ = 0;
}

// Firmware before the merged configuration page used WiFiManager, which left
// the credentials in the Wi-Fi driver's own NVS entry rather than in this
// firmware's settings. Without this, every radar updated over the air would
// come back up in setup mode and have to be re-entered by hand. Runs once: the
// import is recorded, so a network forgotten from the page stays forgotten.
void ImportStoredWiFiCredentials(ConfigurationWebServer& configServer, String& ssid, String& password)
{
  if (configServer.GetStoredString("wifi-imported") == "true")
    return;

  wifi_config_t config = {};
  if (esp_wifi_get_config(WIFI_IF_STA, &config) == ESP_OK && config.sta.ssid[0] != '\0') {
    char buffer[sizeof(config.sta.password) + 1] = {};

    memcpy(buffer, config.sta.ssid, sizeof(config.sta.ssid));
    buffer[sizeof(config.sta.ssid)] = '\0';
    ssid = buffer;

    memcpy(buffer, config.sta.password, sizeof(config.sta.password));
    buffer[sizeof(config.sta.password)] = '\0';
    password = buffer;

    SecureWipe(buffer, sizeof(buffer));
    Serial.printf("Imported Wi-Fi credentials for %s from the previous firmware\n", ssid.c_str());
  }

  configServer.SaveWiFiCredentials(ssid, password);
}

}

void BeginJoin(ConfigurationWebServer& configServer)
{
  storedSsid = configServer.GetStoredString("wifi-ssid");
  storedPassword = configServer.GetStoredString("wifi-pass");

  if (strlen(preconfiguredWifiSsid) > 0) {
    storedSsid = preconfiguredWifiSsid;
    storedPassword = preconfiguredWifiPassword;
  }
  else if (storedSsid.isEmpty()) {
    ImportStoredWiFiCredentials(configServer, storedSsid, storedPassword);
  }

  if (storedSsid.isEmpty())
    return;

  // The retrying is the driver's job, not this module's. Its disconnect handler
  // re-issues the association itself for every transient failure -- no AP found,
  // handshake timeout, a router mid-reboot -- which covers the cases a manual
  // retry here would have been for, and covers them sooner. What it will not do
  // is come back from a disconnect this firmware asked for, so nothing below
  // calls WiFi.disconnect() until the join has been given up on for good.
  WiFi.setAutoReconnect(true);

  // The name the radar gives the router's DHCP server, kept the same as the
  // mDNS name so a router that publishes its leases under .local and the
  // radar's own responder do not disagree about what this device is called.
  // Has to precede WiFi.begin() -- the hostname goes out with the DHCP request.
  WiFi.setHostname(MdnsHostname);

  // Only kicks the driver off; the waiting happens under the boot logo.
  WiFi.begin(storedSsid.c_str(), storedPassword.c_str());
}

void Maintain()
{
  const unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    dnsFailures = 0;
    if (now - lastReconnectAttempt >= RECONNECT_INTERVAL_MS) {
      lastReconnectAttempt = now;
      Serial.println("Wi-Fi disconnected - attempting reconnect");
      Diagnostics::Event("wifi", "station disconnected; reconnecting");
      WiFi.reconnect();
    }
    return;
  }

  if (now - lastHealthCheck < HEALTH_CHECK_INTERVAL_MS)
    return;
  lastHealthCheck = now;

  // A station that stays associated but cannot resolve names or answer on the
  // LAN is not just a DNS problem: the driver itself is wedged. Check for a
  // basic DNS resolution first and then force a full station reinitialization
  // if the link is still unhealthy.
  IPAddress resolvedAddress;
  if (WiFi.hostByName("pool.ntp.org", resolvedAddress) == 1) {
    dnsFailures = 0;
    return;
  }

  ++dnsFailures;
  Serial.printf("Wi-Fi health check failed (%u/%u)\n",
                dnsFailures, DNS_FAILURES_BEFORE_RESTART);
  if (dnsFailures < DNS_FAILURES_BEFORE_RESTART)
    return;

  dnsFailures = 0;
  lastReconnectAttempt = now;
  RestartStationStack();
}

bool JoinPending()
{
  return !storedSsid.isEmpty() && WiFi.status() != WL_CONNECTED;
}

bool FinishJoin()
{
  const bool connected = !storedSsid.isEmpty() && WiFi.status() == WL_CONNECTED;

  if (!connected) {
    // Give up for good. This is the one disconnect that is wanted: it stops the
    // driver reconnecting underneath the setup portal, where the station
    // interface is needed for scanning rather than for joining.
    WiFi.disconnect();

    // Only worth saying when there was something to join -- a radar that has
    // never been set up has not failed at anything.
    if (!storedSsid.isEmpty())
      Serial.printf("Could not join %s within %lums, status %d\n",
                    storedSsid.c_str(), JoinTimeoutMs, WiFi.status());
  }

  // Neither the password nor the SSID has any business sitting on the heap for
  // the rest of the run -- the driver has its own copy of the pair it is using,
  // and nothing past here joins anything. Wiped rather than just released, so
  // the password does not linger in whatever the heap hands out next.
  SecureWipe(const_cast<char*>(storedPassword.c_str()), storedPassword.length());
  storedSsid = String();
  storedPassword = String();
  lastHealthCheck = millis();
  lastReconnectAttempt = millis();
  dnsFailures = 0;

  return connected;
}

void RunSetupPortal(LGFX& tft,
                    ConfigurationWebServer& configServer,
                    FirmwareUpdater& updater,
                    bool recovery)
{
  Serial.println(recovery
    ? "Rapid reboot recovery - starting setup hotspot"
    : "No Wi-Fi connection - starting setup hotspot");

  // AP_STA rather than AP: the page's network list needs the station interface
  // to run a scan, which is not available with the access point alone.
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(SetupHotspotName);
  configServer.Initialise(updater, ConfigurationWebServer::Mode::Setup);

  if (recovery) {
    ShowStatusScreen(tft, "Recovery mode", "Starting setup");
    delay(1000);
  }

  // The code is the way anyone with a phone in their hand should join --
  // scanning it does what typing the SSID in by hand does, minus the chance of
  // a typo. The name stays on screen under it regardless, both as the fallback
  // for a phone whose camera app will not offer to join a network from a code
  // and as confirmation, while the code is in frame, that it is not going to
  // ask for a password once tapped: the network really is open.
  //
  // The heading carries the instruction rather than the old "- SETUP -" label:
  // ShowQrAddressScreen has one heading line, not two, and someone who has never
  // seen this radar before needs to be told to connect more than they need to
  // be told they are in a mode called setup.
  ShowQrAddressScreen(tft,
                      "Connect to WiFi:",
                      SetupHotspotName,
                      { WifiSetupQr::SizeWithin, WifiSetupQr::Draw },
                      "then open",
                      WiFi.softAPIP().toString());

  // A saved network that would not have us may only be away for a while -- a
  // router rebooting at the same hour as the radar, or slower than it to come
  // back from a power cut. So the portal keeps knocking on it. Recovery mode
  // was asked for, so it stays put.
  String savedSsid = configServer.GetStoredString("wifi-ssid");
  String savedPassword = configServer.GetStoredString("wifi-pass");
  if (strlen(preconfiguredWifiSsid) > 0) {
    savedSsid = preconfiguredWifiSsid;
    savedPassword = preconfiguredWifiPassword;
  }
  const bool retrySavedNetwork = !recovery && !savedSsid.isEmpty();
  unsigned long lastAttemptAt = millis();
  bool networkBack = false;

  // Blocking on purpose. Nothing else can usefully run without a network, and
  // loop() is never reached in this mode -- the only ways out are the reboots
  // below, once the page has been saved or the saved network has come back. The
  // captive-portal DNS is polled here because DNSServer has no asynchronous
  // mode of its own.
  while (!configServer.RestartRequested()) {
    configServer.PumpCaptivePortal();

    // Attempted whether or not anyone is on the hotspot: it is an open network,
    // so a phone that joined it once will rejoin it unasked and sit there for
    // good. Slower with someone connected, since an attempt makes the radio
    // leave the hotspot's channel for a moment.
    const unsigned long interval = WiFi.softAPgetStationNum() > 0
      ? PORTAL_RETRY_WITH_CLIENT_MS
      : PORTAL_RETRY_MS;
    if (retrySavedNetwork && millis() - lastAttemptAt >= interval) {
      Serial.printf("Setup hotspot: trying %s again\n", savedSsid.c_str());
      WiFi.setHostname(MdnsHostname);
      WiFi.begin(savedSsid.c_str(), savedPassword.c_str());

      const unsigned long attemptStartedAt = millis();
      while (WiFi.status() != WL_CONNECTED &&
             millis() - attemptStartedAt < PORTAL_ATTEMPT_MS &&
             !configServer.RestartRequested()) {
        configServer.PumpCaptivePortal();
        delay(10);
      }

      if (WiFi.status() == WL_CONNECTED) {
        networkBack = true;
        break;
      }

      // Stop the driver retrying underneath the portal, as FinishJoin did.
      WiFi.disconnect();
      lastAttemptAt = millis();
    }

    delay(2);
  }

  SecureWipe(const_cast<char*>(savedPassword.c_str()), savedPassword.length());

  if (configServer.RestartRequested()) {
    Serial.println("Setup saved - restarting");
    ShowStatusScreen(tft, "Settings saved", "Restarting");
  }
  else if (networkBack) {
    Serial.println("Saved network is back - restarting");
    ShowStatusScreen(tft, "WiFi is back", "Restarting");
  }
  delay(1500);   // let the HTTP response finish going out
  tft.waitDMA(); // make sure the panel bus is idle -- see loop()
  BootRecovery::PrepareForIntentionalRestart();
  ESP.restart();

  while (true)
    delay(1000); // ESP.restart() does not return, but it is not declared that way
}

}
