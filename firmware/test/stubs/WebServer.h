#pragma once
#include "Arduino.h"
#include <functional>
#include <map>
#include <string>
extern std::map<std::string, std::string> stubArgs;      // what the "browser" sent
extern int stubLastCode;
struct WebServer { WebServer(int); void on(const char*, int, std::function<void()>); void onNotFound(std::function<void()>); void begin(); void handleClient();
  String arg(const char*); bool hasArg(const char*); void send(int, const char*, const String&); void sendHeader(const char*, const String&, bool); };
