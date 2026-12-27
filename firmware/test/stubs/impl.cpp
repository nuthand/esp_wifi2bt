#include "Arduino.h"
#include "Preferences.h"
#include "esp_gap_bt_api.h"
#include "WiFi.h"
#include "WebServer.h"
#include "DNSServer.h"
#include <map>
#include <stdarg.h>
SerialT Serial; EspT ESP;
void SerialT::printf(const char* f, ...) { va_list a; va_start(a,f); vprintf(f,a); va_end(a); }
void SerialT::println(const char* s) { puts(s); }
uint64_t EspT::getEfuseMac() { return 0x0000F1E2D3C4B5A6ULL; }     // MAC a6:b5:c4:d3:e2:f1
void EspT::restart() {}
uint32_t millis() { return 0; } void delay(uint32_t) {}
// an in-memory stand-in for the flash settings; every namespace shares one map
static std::map<std::string,std::string> store;
bool Preferences::begin(const char*, bool) { return true; } void Preferences::end() {}
bool Preferences::clear() { store.clear(); return true; }
bool Preferences::isKey(const char* k) { return store.count(k) > 0; }
bool Preferences::remove(const char* k) { return store.erase(k) > 0; }
size_t Preferences::putUChar(const char* k, uint8_t v) { store[k]=std::to_string(v); return 1; }
uint8_t Preferences::getUChar(const char* k, uint8_t d) { return store.count(k)? (uint8_t)atoi(store[k].c_str()) : d; }
size_t Preferences::putUShort(const char* k, uint16_t v) { store[k]=std::to_string(v); return 2; }
uint16_t Preferences::getUShort(const char* k, uint16_t d) { return store.count(k)? (uint16_t)atoi(store[k].c_str()) : d; }
size_t Preferences::putBool(const char* k, bool v) { store[k]=v?"1":"0"; return 1; }
bool Preferences::getBool(const char* k, bool d) { return store.count(k)? store[k]=="1" : d; }
size_t Preferences::putString(const char* k, const char* v) { store[k]=v; return strlen(v); }
size_t Preferences::getString(const char* k, char* o, size_t n) { if(!store.count(k)){o[0]=0;return 0;} strncpy(o,store[k].c_str(),n-1); o[n-1]=0; return strlen(o); }
// Bluetooth helpers: class of device 0 is "not valid", anything else counts as audio when its service bits say so
bool esp_bt_gap_is_valid_cod(uint32_t c) { return c != 0; }
uint32_t esp_bt_gap_get_cod_srvc(uint32_t c) { return c & 0xFFE000; }
uint8_t* esp_bt_gap_resolve_eir_data(uint8_t*, int, uint8_t*) { return nullptr; }
// portal and WiFi
WiFiT WiFi; void WiFiT::mode(int){} void WiFiT::disconnect(){} int WiFiT::scanNetworks(){return 0;} String WiFiT::SSID(int){return "";} void WiFiT::scanDelete(){}
void WiFiT::softAPConfig(IPAddress,IPAddress,IPAddress){} void WiFiT::softAP(const char*){} IPAddress WiFiT::softAPIP(){return IPAddress();}
WebServer::WebServer(int){} void WebServer::on(const char*,int,std::function<void()>){} void WebServer::onNotFound(std::function<void()>){} void WebServer::begin(){} void WebServer::handleClient(){}
std::map<std::string, std::string> stubArgs; int stubLastCode = 0;
String WebServer::arg(const char* n){return stubArgs.count(n) ? String(stubArgs[n].c_str()) : String("");} bool WebServer::hasArg(const char* n){return stubArgs.count(n) > 0;} void WebServer::send(int c,const char*,const String&){stubLastCode = c;} void WebServer::sendHeader(const char*,const String&,bool){}
void DNSServer::start(int,const char*,IPAddress){} void DNSServer::processNextRequest(){}
