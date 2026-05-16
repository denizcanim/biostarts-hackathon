#pragma once
#include <stdint.h>
#include "zpp_sensor.h"

void zpp_ble_service_init(void);
void zpp_ble_advertising_start(void);
void zpp_ble_notify(uint16_t conn_handle, const zpp_measurement_t *meas);
