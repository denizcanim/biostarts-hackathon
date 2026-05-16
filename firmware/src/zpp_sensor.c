/**
 * zpp_sensor.c — AS7265x Spectral Sensor Driver + ZPP Ratio Calculation
 *
 * Physics background:
 *   Zinc Protoporphyrin (ZPP) is a fluorescent compound that accumulates in
 *   red blood cells when iron is unavailable for haemoglobin synthesis.
 *   It absorbs at ~420 nm (Soret band) and emits at ~594 nm.
 *   The ZPP ratio = (emission fluorescence / excitation reflectance) × 1000
 *   is expressed in µmol/mol haem and correlates with iron deficiency severity.
 *
 * Sensor:
 *   AS7265x is a 3-chip spectral IC covering 410–940 nm in 18 channels (~35 nm
 *   bandwidth each). We use channels near 420 nm for excitation (Soret band)
 *   and ~590–630 nm for emission capture.
 *
 * LED control:
 *   420 nm LED is driven via a MOSFET gate on P0.17.  We take LED-off samples
 *   first to capture ambient/dark noise, then LED-on samples; subtracting the
 *   two removes background fluorescence from skin and ambient light.
 */

#include "zpp_sensor.h"
#include "nrf_drv_twi.h"      /* I2C (TWI) driver */
#include "nrf_gpio.h"
#include "nrf_delay.h"
#include "nrf_log.h"
#include "app_error.h"
#include <math.h>
#include <string.h>

/* ── I2C config ──────────────────────────────────────────────────────────── */
#define TWI_INSTANCE_ID   0
#define AS7265X_ADDR      0x49   /* 7-bit I2C address, ADDR pin pulled low */
#define SCL_PIN           NRF_GPIO_PIN_MAP(0, 27)
#define SDA_PIN           NRF_GPIO_PIN_MAP(0, 26)

/* ── LED GPIO ────────────────────────────────────────────────────────────── */
/* MOSFET gate: high = LED on, low = LED off */
#define LED_420NM_PIN     NRF_GPIO_PIN_MAP(0, 17)

/* ── AS7265x registers ───────────────────────────────────────────────────── */
#define AS7265X_STATUS    0x00
#define AS7265X_WRITE     0x01
#define AS7265X_READ      0x02

/* Virtual registers for channel data (AS72651 master device) */
#define AS7265X_CH_A      0x08   /* ~410 nm — Soret excitation band */
#define AS7265X_CH_B      0x0A   /* ~435 nm */
#define AS7265X_CH_C      0x0C   /* ~460 nm */
#define AS7265X_CH_D      0x0E   /* ~485 nm */
#define AS7265X_CH_E      0x10   /* ~510 nm */
#define AS7265X_CH_F      0x12   /* ~535 nm */
/* AS72652 slave — emission-range channels routed via virtual register space */
#define AS7265X_CH_G      0x14   /* ~560 nm */
#define AS7265X_CH_H      0x16   /* ~585 nm — ZPP emission peak */
#define AS7265X_CH_R      0x18   /* ~610 nm — ZPP emission tail */

#define AS7265X_INT_TIME  0x05   /* Integration time register */
#define AS7265X_GAIN      0x04   /* Gain register */
#define AS7265X_MODE      0x04   /* Measurement mode (bits 3:2) */

/* Gain=16x → best SNR at low fluorescence levels; integration=50ms × 2.8 ms/unit */
#define GAIN_16X          0x02
#define INT_TIME_50MS     0x12   /* 18 × 2.8 ms ≈ 50 ms */

/* Background subtraction: average this many off-samples before each measurement */
#define BG_SAMPLES        4

/* Minimum raw ADC counts to declare a valid signal (avoid divide-by-zero) */
#define MIN_SIGNAL_COUNTS 200

static nrf_drv_twi_t m_twi = NRF_DRV_TWI_INSTANCE(TWI_INSTANCE_ID);
static volatile bool m_xfer_done = false;

/* ── TWI event handler ───────────────────────────────────────────────────── */
static void twi_handler(nrf_drv_twi_evt_t const *p_event, void *p_context)
{
    if (p_event->type == NRF_DRV_TWI_EVT_DONE)
    {
        m_xfer_done = true;
    }
}

/* ── Low-level virtual register access ──────────────────────────────────── */
/**
 * Write to an AS7265x virtual register via the two-byte protocol:
 *   1. Poll status register until TX buffer is empty
 *   2. Write register address to WRITE register (0x01)
 *   3. Poll until TX empty again, then write data byte
 */
static ret_code_t as7265x_write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2];
    ret_code_t err;

    /* Step 1: wait for TX ready */
    uint8_t status;
    uint32_t timeout = 1000;
    do {
        buf[0] = AS7265X_STATUS;
        m_xfer_done = false;
        nrf_drv_twi_tx(&m_twi, AS7265X_ADDR, buf, 1, true);
        while (!m_xfer_done);
        m_xfer_done = false;
        nrf_drv_twi_rx(&m_twi, AS7265X_ADDR, &status, 1);
        while (!m_xfer_done);
    } while ((status & 0x02) && --timeout);   /* bit 1 = TX_VALID */

    if (!timeout) return NRF_ERROR_TIMEOUT;

    /* Step 2: write virtual register address with write flag (bit 7 set) */
    buf[0] = AS7265X_WRITE;
    buf[1] = reg | 0x80;
    m_xfer_done = false;
    err = nrf_drv_twi_tx(&m_twi, AS7265X_ADDR, buf, 2, false);
    while (!m_xfer_done);

    /* Step 3: write data value */
    timeout = 1000;
    do {
        buf[0] = AS7265X_STATUS;
        m_xfer_done = false;
        nrf_drv_twi_tx(&m_twi, AS7265X_ADDR, buf, 1, true);
        while (!m_xfer_done);
        m_xfer_done = false;
        nrf_drv_twi_rx(&m_twi, AS7265X_ADDR, &status, 1);
        while (!m_xfer_done);
    } while ((status & 0x02) && --timeout);

    buf[0] = AS7265X_WRITE;
    buf[1] = val;
    m_xfer_done = false;
    err = nrf_drv_twi_tx(&m_twi, AS7265X_ADDR, buf, 2, false);
    while (!m_xfer_done);

    return err;
}

/**
 * Read a 16-bit channel value (two consecutive 8-bit registers, MSB first).
 */
static ret_code_t as7265x_read_channel(uint8_t reg, uint16_t *out)
{
    uint8_t buf[2];
    ret_code_t err;

    /* Point to MSB register */
    buf[0] = AS7265X_WRITE;
    buf[1] = reg;
    m_xfer_done = false;
    err = nrf_drv_twi_tx(&m_twi, AS7265X_ADDR, buf, 2, false);
    while (!m_xfer_done);
    if (err != NRF_SUCCESS) return err;

    /* Read MSB from READ register */
    uint8_t msb, lsb;
    buf[0] = AS7265X_READ;
    m_xfer_done = false;
    nrf_drv_twi_tx(&m_twi, AS7265X_ADDR, buf, 1, true);
    while (!m_xfer_done);
    m_xfer_done = false;
    nrf_drv_twi_rx(&m_twi, AS7265X_ADDR, &msb, 1);
    while (!m_xfer_done);

    /* Repeat for LSB (next register = reg + 1) */
    buf[1] = reg + 1;
    m_xfer_done = false;
    nrf_drv_twi_tx(&m_twi, AS7265X_ADDR, buf, 2, false);
    while (!m_xfer_done);
    buf[0] = AS7265X_READ;
    m_xfer_done = false;
    nrf_drv_twi_tx(&m_twi, AS7265X_ADDR, buf, 1, true);
    while (!m_xfer_done);
    m_xfer_done = false;
    nrf_drv_twi_rx(&m_twi, AS7265X_ADDR, &lsb, 1);
    while (!m_xfer_done);

    *out = ((uint16_t)msb << 8) | lsb;
    return NRF_SUCCESS;
}

/* ── Public API ──────────────────────────────────────────────────────────── */
ret_code_t zpp_sensor_init(void)
{
    ret_code_t err;

    /* Configure 420 nm LED pin as output, start low (LED off) */
    nrf_gpio_cfg_output(LED_420NM_PIN);
    nrf_gpio_pin_clear(LED_420NM_PIN);

    /* Initialise TWI (I2C) at 400 kHz */
    nrf_drv_twi_config_t twi_cfg = {
        .scl                = SCL_PIN,
        .sda                = SDA_PIN,
        .frequency          = NRF_DRV_TWI_FREQ_400K,
        .interrupt_priority = APP_IRQ_PRIORITY_HIGH,
        .clear_bus_init     = false,
    };
    err = nrf_drv_twi_init(&m_twi, &twi_cfg, twi_handler, NULL);
    APP_ERROR_CHECK(err);
    nrf_drv_twi_enable(&m_twi);

    /* Configure AS7265x: gain, integration time, one-shot mode */
    err = as7265x_write_reg(AS7265X_GAIN, GAIN_16X);
    APP_ERROR_CHECK(err);
    err = as7265x_write_reg(AS7265X_INT_TIME, INT_TIME_50MS);
    APP_ERROR_CHECK(err);

    /* Mode 3 = one-shot all channels */
    err = as7265x_write_reg(AS7265X_MODE, (GAIN_16X | (3 << 2)));
    APP_ERROR_CHECK(err);

    NRF_LOG_INFO("AS7265x initialised (gain=16x, int=50ms)");
    return NRF_SUCCESS;
}

/**
 * Take one complete ZPP measurement:
 *   1. Capture BG_SAMPLES background frames (LED off) → average each channel
 *   2. Turn LED on, wait for sensor integration, capture one LED-on frame
 *   3. Subtract averaged background from LED-on frame → net fluorescence
 *   4. Compute ZPP ratio from net channels; estimate signal quality
 */
ret_code_t zpp_sensor_measure(zpp_measurement_t *out)
{
    ret_code_t err;
    uint32_t bg_excite = 0, bg_emit = 0;   /* Summed background counts */
    uint16_t ch_excite, ch_emit;

    /* ── Background subtraction: LED-off samples ────────────────────────── */
    /* We capture ambient fluorescence + detector dark current to subtract.
       Skin autofluorescence and any stray room-light are removed this way.   */
    for (int i = 0; i < BG_SAMPLES; i++)
    {
        /* Trigger one-shot measurement */
        as7265x_write_reg(AS7265X_MODE, (GAIN_16X | (3 << 2)));
        nrf_delay_ms(60);   /* Wait for integration (50 ms + margin) */

        err = as7265x_read_channel(AS7265X_CH_A, &ch_excite);  /* 410 nm */
        if (err != NRF_SUCCESS) return err;
        err = as7265x_read_channel(AS7265X_CH_H, &ch_emit);    /* 585 nm */
        if (err != NRF_SUCCESS) return err;

        bg_excite += ch_excite;
        bg_emit   += ch_emit;
    }
    bg_excite /= BG_SAMPLES;
    bg_emit   /= BG_SAMPLES;

    /* ── LED-on measurement: 420 nm excitation ──────────────────────────── */
    nrf_gpio_pin_set(LED_420NM_PIN);          /* Switch on MOSFET */
    nrf_delay_ms(5);                          /* Allow LED forward current to settle */

    as7265x_write_reg(AS7265X_MODE, (GAIN_16X | (3 << 2)));
    nrf_delay_ms(60);

    err = as7265x_read_channel(AS7265X_CH_A, &ch_excite);
    if (err != NRF_SUCCESS) { nrf_gpio_pin_clear(LED_420NM_PIN); return err; }
    err = as7265x_read_channel(AS7265X_CH_H, &ch_emit);
    if (err != NRF_SUCCESS) { nrf_gpio_pin_clear(LED_420NM_PIN); return err; }

    nrf_gpio_pin_clear(LED_420NM_PIN);        /* LED off — minimise thermal load */

    /* ── Net signal after background subtraction ────────────────────────── */
    int32_t net_excite = (int32_t)ch_excite - (int32_t)bg_excite;
    int32_t net_emit   = (int32_t)ch_emit   - (int32_t)bg_emit;

    /* Clamp negatives to zero (can occur if ambient light decreased mid-sample) */
    if (net_excite < 0) net_excite = 0;
    if (net_emit   < 0) net_emit   = 0;

    /* ── Signal quality: 0–100 based on excitation channel magnitude ─────── */
    /* Below MIN_SIGNAL_COUNTS the earring isn't in contact with the earlobe. */
    uint8_t quality = 0;
    if (net_excite >= MIN_SIGNAL_COUNTS)
    {
        uint32_t q = (net_excite * 100UL) / 65535UL;  /* Scale to 0-100 */
        quality = (uint8_t)(q > 100 ? 100 : q);
    }

    /* ── ZPP ratio (µmol/mol haem × 10 for fixed-point BLE encoding) ───── */
    /* Ratio = (emission / excitation) × 1000; the 1000 factor is conventional
       in clinical ZPP haemat-fluorometers (AVIV, Proto-Hemo).                */
    uint16_t zpp_ratio_raw = 0;
    if (net_excite >= MIN_SIGNAL_COUNTS)
    {
        /* Multiply first to preserve precision before integer division */
        zpp_ratio_raw = (uint16_t)((net_emit * 1000UL) / net_excite);
    }

    /* ── Hb index: monotone proxy before full calibration pipeline ───────── */
    /* The dashboard's ZPPProcessor class performs full ln-based calibration.
       Here we send a coarse 8-bit index: 255 = Hb ~18 g/dL, 0 = Hb ~4 g/dL. */
    uint8_t hb_index = (zpp_ratio_raw < 200)
        ? (uint8_t)(255 - (zpp_ratio_raw * 255UL / 200UL))
        : 0;

    /* ── Pack 4-byte BLE payload ─────────────────────────────────────────── */
    out->zpp_ratio_hi   = (uint8_t)(zpp_ratio_raw >> 8);
    out->zpp_ratio_lo   = (uint8_t)(zpp_ratio_raw & 0xFF);
    out->hb_index       = hb_index;
    out->signal_quality = quality;
    out->zpp_ratio      = zpp_ratio_raw;

    NRF_LOG_DEBUG("net_excite=%d  net_emit=%d  ZPP=%u  quality=%u",
                  net_excite, net_emit, zpp_ratio_raw, quality);

    return NRF_SUCCESS;
}
