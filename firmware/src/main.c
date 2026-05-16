/**
 * main.c — ZPP Earring Firmware Entry Point
 *
 * MCU:      nRF52833
 * SDK:      nRF5 SDK 17.x
 * SD:       SoftDevice S140
 *
 * Boot sequence:
 *   1. Initialise clocks, logging, power management
 *   2. Start BLE stack and advertise custom ZPP service
 *   3. Register app_timer for 2-minute measurement cycle
 *   4. Enter scheduler loop; sleep between events via nrf_pwr_mgmt_run
 */

#include <stdint.h>
#include <stdbool.h>
#include "nordic_common.h"
#include "nrf.h"
#include "app_error.h"
#include "app_timer.h"
#include "app_scheduler.h"
#include "nrf_pwr_mgmt.h"
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
#include "nrf_sdh.h"
#include "nrf_sdh_ble.h"
#include "nrf_sdh_soc.h"

#include "zpp_sensor.h"
#include "ble_service.h"

/* ── Scheduler config ────────────────────────────────────────────────────── */
#define SCHED_MAX_EVENT_DATA_SIZE  APP_TIMER_SCHED_EVENT_DATA_SIZE
#define SCHED_QUEUE_SIZE           16

/* ── Measurement timer ───────────────────────────────────────────────────── */
/* ZPP accumulates on a timescale of hours; 2-min poll is a good trade-off
   between responsiveness and battery drain.                                  */
#define MEAS_INTERVAL_MS           (2 * 60 * 1000UL)   /* 2 minutes */

APP_TIMER_DEF(m_meas_timer);

/* ── BLE connection handle ───────────────────────────────────────────────── */
static uint16_t m_conn_handle = BLE_CONN_HANDLE_INVALID;

/* ── Forward declarations ────────────────────────────────────────────────── */
static void measurement_timer_handler(void *p_context);
static void ble_evt_handler(ble_evt_t const *p_ble_evt, void *p_context);

/* =========================================================================
   Logging
   ========================================================================= */
static void log_init(void)
{
    ret_code_t err = NRF_LOG_INIT(NULL);
    APP_ERROR_CHECK(err);
    NRF_LOG_DEFAULT_BACKENDS_INIT();
}

/* =========================================================================
   Timers
   ========================================================================= */
static void timers_init(void)
{
    ret_code_t err = app_timer_init();
    APP_ERROR_CHECK(err);

    err = app_timer_create(&m_meas_timer,
                           APP_TIMER_MODE_REPEATED,
                           measurement_timer_handler);
    APP_ERROR_CHECK(err);
}

static void timers_start(void)
{
    ret_code_t err = app_timer_start(m_meas_timer,
                                     APP_TIMER_TICKS(MEAS_INTERVAL_MS),
                                     NULL);
    APP_ERROR_CHECK(err);
}

/* =========================================================================
   Power management
   ========================================================================= */
static void power_management_init(void)
{
    ret_code_t err = nrf_pwr_mgmt_init();
    APP_ERROR_CHECK(err);
}

/* =========================================================================
   BLE stack
   ========================================================================= */
NRF_SDH_BLE_OBSERVER(m_ble_observer, 3, ble_evt_handler, NULL);

static void ble_stack_init(void)
{
    ret_code_t err;

    err = nrf_sdh_enable_request();
    APP_ERROR_CHECK(err);

    /* Configure BLE with default settings + RAM start address */
    uint32_t ram_start = 0;
    err = nrf_sdh_ble_default_cfg_set(1, &ram_start);
    APP_ERROR_CHECK(err);

    err = nrf_sdh_ble_enable(&ram_start);
    APP_ERROR_CHECK(err);
}

static void ble_evt_handler(ble_evt_t const *p_ble_evt, void *p_context)
{
    switch (p_ble_evt->header.evt_id)
    {
        case BLE_GAP_EVT_CONNECTED:
            NRF_LOG_INFO("BLE connected");
            m_conn_handle = p_ble_evt->evt.gap_evt.conn_handle;
            break;

        case BLE_GAP_EVT_DISCONNECTED:
            NRF_LOG_INFO("BLE disconnected");
            m_conn_handle = BLE_CONN_HANDLE_INVALID;
            /* Restart advertising so the phone can reconnect */
            zpp_ble_advertising_start();
            break;

        default:
            break;
    }
}

/* =========================================================================
   Measurement timer callback
   Runs in scheduler context (not ISR) for safe I2C access.
   ========================================================================= */
static void measurement_timer_handler(void *p_context)
{
    UNUSED_PARAMETER(p_context);

    zpp_measurement_t meas;

    /* Acquire spectral sample; background subtraction inside zpp_sensor.c */
    ret_code_t err = zpp_sensor_measure(&meas);
    if (err != NRF_SUCCESS)
    {
        NRF_LOG_WARNING("Sensor read failed: 0x%08X", err);
        return;
    }

    NRF_LOG_INFO("ZPP ratio: %u  Hb idx: %u  Quality: %u",
                 meas.zpp_ratio, meas.hb_index, meas.signal_quality);

    /* Push 4-byte payload over BLE GATT notify characteristic */
    if (m_conn_handle != BLE_CONN_HANDLE_INVALID)
    {
        zpp_ble_notify(m_conn_handle, &meas);
    }
}

/* =========================================================================
   Main
   ========================================================================= */
int main(void)
{
    log_init();
    NRF_LOG_INFO("ZPP Earring firmware starting");

    /* Peripheral init order matters: clocks before BLE, I2C before sensor */
    timers_init();
    power_management_init();
    ble_stack_init();

    zpp_ble_service_init();
    zpp_ble_advertising_start();

    zpp_sensor_init();   /* Configure AS7265x, set gain/integration time */

    timers_start();

    NRF_LOG_INFO("Scheduler running — sleeping between 2-min measurements");

    /* Main loop: feed the scheduler, flush logs, sleep until next event.
       nrf_pwr_mgmt_run() calls sd_app_evt_wait() which gates the CPU clock,
       keeping the average current in the low-µA range between measurements. */
    for (;;)
    {
        app_sched_execute();
        if (NRF_LOG_PROCESS() == false)
        {
            nrf_pwr_mgmt_run();
        }
    }
}
