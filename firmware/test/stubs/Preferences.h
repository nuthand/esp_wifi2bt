#pragma once
#include "Arduino.h"
struct Preferences {
  bool begin(const char*, bool); void end(); bool clear(); bool remove(const char*); bool isKey(const char*);
  size_t putUChar(const char*, uint8_t); uint8_t getUChar(const char*, uint8_t);
  size_t putUShort(const char*, uint16_t); uint16_t getUShort(const char*, uint16_t);
  size_t putBool(const char*, bool); bool getBool(const char*, bool);
  size_t putString(const char*, const char*); size_t getString(const char*, char*, size_t);
};
