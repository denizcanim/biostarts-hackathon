#pragma once
#include <stdint.h>
#include "sdk_errors.h"

/**
 * Packed measurement returned by zpp_sensor_measure().
 * Fields map directly to the 4-byte BLE payload.
 */
typedef struct {
    uint8_t  zpp_ratio_hi;    /* ZPP ratio [15:8] */
    uint8_t  zpp_ratio_lo;    /* ZPP ratio [7:0]  */
    uint8_t  hb_index;        /* Coarse Hb proxy, 0-255 */
    uint8_t  signal_quality;  /* Contact quality, 0-100 */
    uint16_t zpp_ratio;       /* Decoded ratio (convenience) */
} zpp_measurement_t;

ret_code_t zpp_sensor_init(void);
ret_code_t zpp_sensor_measure(zpp_measurement_t *out);
