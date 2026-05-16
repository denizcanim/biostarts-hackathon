/**
 * ble_service.c — Custom BLE GATT Service for ZPP Earring
 *
 * GATT layout:
 *   Service UUID:          0x1800 (custom base: 6E400001-B5A3-F393-E0A9-E50E24DCCA9E)
 *   Characteristic UUID:   ZPP_MEAS_CHAR_UUID (notify, 4 bytes)
 *
 * Payload format (4 bytes, big-endian ZPP ratio):
 *   Byte 0: zpp_ratio[15:8]  — ZPP ratio high byte
 *   Byte 1: zpp_ratio[7:0]   — ZPP ratio low byte
 *   Byte 2: hb_index         — Hb proxy index 0-255
 *   Byte 3: signal_quality   — 0-100; discard frame if < 30
 *
 * BLE parameters:
 *   Connection interval: 100 ms (slave latency 0, supervision 4 s)
 *   TX power: 0 dBm (earring is worn close to phone)
 *   Advertising: fast 100 ms for 30 s, then slow 1 s (battery saving)
 */

#include "ble_service.h"
#include "ble.h"
#include "ble_srv_common.h"
#include "ble_advertising.h"
#include "ble_conn_params.h"
#include "nrf_sdh_ble.h"
#include "nrf_ble_gatt.h"
#include "nrf_log.h"
#include "app_error.h"
#include <string.h>

/* ── UUIDs ───────────────────────────────────────────────────────────────── */
/* 128-bit base UUID; 16-bit service/char UUIDs are substituted at bytes 12-13 */
#define ZPP_BASE_UUID   {{0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, \
                          0x93, 0xF3, 0xA3, 0xB5, 0x00, 0x00, 0x40, 0x6E}}
#define ZPP_SERVICE_UUID    0x0001
#define ZPP_MEAS_CHAR_UUID  0x0002

/* ── Advertising intervals ───────────────────────────────────────────────── */
#define ADV_FAST_INTERVAL   MSEC_TO_UNITS(100,  UNIT_0_625_MS)
#define ADV_FAST_TIMEOUT    30   /* seconds */
#define ADV_SLOW_INTERVAL   MSEC_TO_UNITS(1000, UNIT_0_625_MS)
#define ADV_SLOW_TIMEOUT    0    /* advertise indefinitely in slow mode */

/* ── Connection parameters ───────────────────────────────────────────────── */
#define MIN_CONN_INTERVAL   MSEC_TO_UNITS(100, UNIT_1_25_MS)
#define MAX_CONN_INTERVAL   MSEC_TO_UNITS(200, UNIT_1_25_MS)
#define SLAVE_LATENCY       0
#define CONN_SUP_TIMEOUT    MSEC_TO_UNITS(4000, UNIT_10_MS)

/* ── Module state ────────────────────────────────────────────────────────── */
static uint16_t          m_service_handle;
static ble_gatts_char_handles_t m_meas_char_handles;
static uint8_t           m_uuid_type;   /* Assigned by sd_ble_uuid_vs_add */

NRF_BLE_GATT_DEF(m_gatt);
BLE_ADVERTISING_DEF(m_advertising);

/* ── GAP parameters ──────────────────────────────────────────────────────── */
static void gap_params_init(void)
{
    ret_code_t err;
    ble_gap_conn_params_t   gap_conn_params = {0};
    ble_gap_conn_sec_mode_t sec_mode;

    BLE_GAP_CONN_SEC_MODE_SET_OPEN(&sec_mode);

    err = sd_ble_gap_device_name_set(&sec_mode,
                                     (const uint8_t *)"ZPP-Earring",
                                     strlen("ZPP-Earring"));
    APP_ERROR_CHECK(err);

    gap_conn_params.min_conn_interval = MIN_CONN_INTERVAL;
    gap_conn_params.max_conn_interval = MAX_CONN_INTERVAL;
    gap_conn_params.slave_latency     = SLAVE_LATENCY;
    gap_conn_params.conn_sup_timeout  = CONN_SUP_TIMEOUT;

    err = sd_ble_gap_ppcp_set(&gap_conn_params);
    APP_ERROR_CHECK(err);
}

/* ── GATT characteristic: ZPP measurement (notify, 4 bytes) ─────────────── */
static void zpp_measurement_char_add(void)
{
    ret_code_t          err;
    ble_gatts_char_md_t char_md = {0};
    ble_gatts_attr_md_t cccd_md = {0};
    ble_gatts_attr_t    attr_char_value = {0};
    ble_gatts_attr_md_t attr_md = {0};
    ble_uuid_t          ble_uuid;

    /* CCCD: readable/writable without encryption (earring is single-user) */
    BLE_GAP_CONN_SEC_MODE_SET_OPEN(&cccd_md.read_perm);
    BLE_GAP_CONN_SEC_MODE_SET_OPEN(&cccd_md.write_perm);
    cccd_md.vloc = BLE_GATTS_VLOC_STACK;

    char_md.char_props.notify = 1;
    char_md.p_cccd_md         = &cccd_md;

    ble_uuid.type = m_uuid_type;
    ble_uuid.uuid = ZPP_MEAS_CHAR_UUID;

    BLE_GAP_CONN_SEC_MODE_SET_OPEN(&attr_md.read_perm);
    BLE_GAP_CONN_SEC_MODE_SET_NO_ACCESS(&attr_md.write_perm);
    attr_md.vloc = BLE_GATTS_VLOC_STACK;

    /* 4-byte ZPP measurement payload */
    uint8_t init_val[4] = {0};
    attr_char_value.p_uuid    = &ble_uuid;
    attr_char_value.p_attr_md = &attr_md;
    attr_char_value.init_len  = sizeof(init_val);
    attr_char_value.max_len   = sizeof(init_val);
    attr_char_value.p_value   = init_val;

    err = sd_ble_gatts_characteristic_add(m_service_handle,
                                          &char_md,
                                          &attr_char_value,
                                          &m_meas_char_handles);
    APP_ERROR_CHECK(err);
}

/* ── Service initialisation ──────────────────────────────────────────────── */
void zpp_ble_service_init(void)
{
    ret_code_t err;
    ble_uuid_t ble_uuid;
    ble_uuid128_t base_uuid = ZPP_BASE_UUID;

    gap_params_init();

    err = nrf_ble_gatt_init(&m_gatt, NULL);
    APP_ERROR_CHECK(err);

    /* Register vendor-specific 128-bit base UUID with SoftDevice */
    err = sd_ble_uuid_vs_add(&base_uuid, &m_uuid_type);
    APP_ERROR_CHECK(err);

    ble_uuid.type = m_uuid_type;
    ble_uuid.uuid = ZPP_SERVICE_UUID;

    err = sd_ble_gatts_service_add(BLE_GATTS_SRVC_TYPE_PRIMARY,
                                   &ble_uuid,
                                   &m_service_handle);
    APP_ERROR_CHECK(err);

    zpp_measurement_char_add();

    NRF_LOG_INFO("ZPP BLE service registered (handle=0x%04X)", m_service_handle);
}

/* ── Advertising ─────────────────────────────────────────────────────────── */
void zpp_ble_advertising_start(void)
{
    ret_code_t err;
    ble_advertising_init_t init = {0};

    init.advdata.name_type          = BLE_ADVDATA_FULL_NAME;
    init.advdata.include_appearance = false;
    init.advdata.flags              = BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE;

    /* Fast advertising → slow advertising sequence */
    init.config.ble_adv_fast_enabled  = true;
    init.config.ble_adv_fast_interval = ADV_FAST_INTERVAL;
    init.config.ble_adv_fast_timeout  = ADV_FAST_TIMEOUT;
    init.config.ble_adv_slow_enabled  = true;
    init.config.ble_adv_slow_interval = ADV_SLOW_INTERVAL;
    init.config.ble_adv_slow_timeout  = ADV_SLOW_TIMEOUT;

    err = ble_advertising_init(&m_advertising, &init);
    APP_ERROR_CHECK(err);

    ble_advertising_conn_cfg_tag_set(&m_advertising, 1);

    err = ble_advertising_start(&m_advertising, BLE_ADV_MODE_FAST);
    APP_ERROR_CHECK(err);

    NRF_LOG_INFO("BLE advertising started");
}

/* ── Notify: push 4-byte ZPP payload to connected client ────────────────── */
void zpp_ble_notify(uint16_t conn_handle, const zpp_measurement_t *meas)
{
    ret_code_t err;
    uint16_t   len = 4;

    uint8_t payload[4] = {
        meas->zpp_ratio_hi,
        meas->zpp_ratio_lo,
        meas->hb_index,
        meas->signal_quality,
    };

    ble_gatts_hvx_params_t hvx_params = {
        .handle = m_meas_char_handles.value_handle,
        .type   = BLE_GATT_HVX_NOTIFICATION,
        .offset = 0,
        .p_len  = &len,
        .p_data = payload,
    };

    err = sd_ble_gatts_hvx(conn_handle, &hvx_params);
    if (err != NRF_SUCCESS && err != NRF_ERROR_INVALID_STATE)
    {
        /* NRF_ERROR_INVALID_STATE = CCCD not enabled; not a hard error */
        NRF_LOG_WARNING("hvx error: 0x%08X", err);
    }
}
