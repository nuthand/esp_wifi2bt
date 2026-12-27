#pragma once
#include "Arduino.h"
enum { WIFI_STA, WIFI_AP };
struct WiFiT { void mode(int); void disconnect(); int scanNetworks(); String SSID(int); void scanDelete(); void softAPConfig(IPAddress,IPAddress,IPAddress); void softAP(const char*); IPAddress softAPIP(); } extern WiFi;
