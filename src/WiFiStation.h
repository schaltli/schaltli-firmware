#pragma once
#include <WiFi.h>
#include <esp_wifi.h>

// The radio in station mode, with the channels of Europe. Without them
// ESP-IDF searches channels 1 to 11 only, and a router on 12 or 13 - allowed
// in Europe, the GL-X3000 in the van sends on 13 - never shows in the WiFi
// list (2026-12-07). Set by hand: with 802.11d («auto») the search before
// the first join stayed on 1 to 11.
inline void wifiStation()
{
  WiFi.mode(WIFI_STA);
  wifi_country_t country = {};
  country.cc[0] = 'C';
  country.cc[1] = 'H';
  country.cc[2] = ' ';
  country.schan = 1;
  country.nchan = 13;
  country.max_tx_power = 20;
  country.policy = WIFI_COUNTRY_POLICY_MANUAL;
  esp_err_t err = esp_wifi_set_country(&country);
  if (err != ESP_OK) Serial.printf("[wifi] country not set: %s\n", esp_err_to_name(err));
}
