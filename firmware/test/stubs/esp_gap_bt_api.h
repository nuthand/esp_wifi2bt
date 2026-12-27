#pragma once
#include "Arduino.h"
enum esp_bt_gap_dev_prop_type_t { ESP_BT_GAP_DEV_PROP_BDNAME=1, ESP_BT_GAP_DEV_PROP_COD, ESP_BT_GAP_DEV_PROP_RSSI, ESP_BT_GAP_DEV_PROP_EIR };
struct esp_bt_gap_dev_prop_t { esp_bt_gap_dev_prop_type_t type; int len; void* val; };
struct esp_bt_gap_cb_param_t { struct { uint8_t bda[6]; int num_prop; esp_bt_gap_dev_prop_t* prop; } disc_res; };
enum { ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME=9, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME=8, ESP_BT_COD_SRVC_RENDERING=0x40000, ESP_BT_COD_SRVC_AUDIO=0x200000 };
bool esp_bt_gap_is_valid_cod(uint32_t); uint32_t esp_bt_gap_get_cod_srvc(uint32_t);
uint8_t* esp_bt_gap_resolve_eir_data(uint8_t*, int, uint8_t*);
