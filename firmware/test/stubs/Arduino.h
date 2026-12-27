// Minimal stand-ins for the Arduino and ESP32 headers, enough to compile config.h, pairing.h, portal.h and
// discovery.h on a PC and test their logic. Not a simulation of the hardware.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <string>
typedef int esp_err_t; enum { ESP_OK = 0 };
#define F(x) x
#define HTTP_GET 0
#define HTTP_POST 1
struct String : std::string {
  String() {} String(const char* s) : std::string(s) {} String(const std::string& s) : std::string(s) {}
  String(unsigned v) : std::string(std::to_string(v)) {}
  String& operator+=(const char* s) { append(s); return *this; } String& operator+=(const String& s) { append(s); return *this; }
  String& operator+=(char c) { push_back(c); return *this; }
  unsigned length() const { return (unsigned)size(); } void trim() {} long toInt() const { return atol(c_str()); }
  int indexOf(const String& s) const { size_t p = find(s); return p == npos ? -1 : (int)p; }
  bool operator==(const char* s) const { return compare(s) == 0; }
};
inline String operator+(const String& a, const String& b) { return String(std::string(a) + std::string(b)); }
inline String operator+(const char* a, const String& b) { return String(std::string(a) + std::string(b)); }
inline String operator+(const String& a, const char* b) { return String(std::string(a) + b); }
struct SerialT { void printf(const char*, ...) __attribute__((format(printf,2,3))); void println(const char*); } extern Serial;
struct EspT { uint64_t getEfuseMac(); void restart(); } extern ESP;
uint32_t millis(); void delay(uint32_t);
struct IPAddress { IPAddress(int,int,int,int){} IPAddress(){} String toString() const { return "192.168.4.1"; } };
