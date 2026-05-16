# ZPP Earring — Non-invasive Iron Deficiency Anaemia Monitor

A wearable earring that measures **Zinc Protoporphyrin (ZPP)** fluorescence from the earlobe to screen for iron deficiency anaemia — non-invasively and continuously.

ZPP accumulates in red blood cells when iron is unavailable for haemoglobin synthesis. Its ratio to total haem (µmol/mol) rises detectably before Hb falls, enabling pre-anaemic detection.

---

## Hardware BOM

| # | Component | Part number | Notes |
|---|-----------|-------------|-------|
| 1 | MCU | Nordic nRF52833 (QFN48) | BLE 5.3, 64 MHz Cortex-M4F |
| 2 | Spectral sensor | AMS AS7265x (3-chip set) | 18-channel 410–940 nm, I2C |
| 3 | 420 nm LED | Würth 150141BS73100 | 420 nm peak, 2.8 V forward |
| 4 | LED MOSFET | SI2302 (SOT-23) | Logic-level N-channel, gate on P0.17 |
| 5 | Gate resistor | 100 Ω 0402 | Current-limit for MOSFET gate |
| 6 | LED resistor | 47 Ω 0402 | Sets I_LED ≈ 6 mA from 3 V rail |
| 7 | LDO regulator | TLV742P 3.0 V | Ultra-low quiescent (25 µA) |
| 8 | Battery | LIR1632 Li-ion coin | 3.7 V nominal, 35 mAh |
| 9 | Charging IC | BQ25180 | 200 mA USB-C charger |
| 10 | Decoupling caps | 100 nF + 10 µF 0402 | Per supply rail |
| 11 | I2C pull-ups | 4.7 kΩ 0402 × 2 | SCL/SDA to 3 V |
| 12 | PCB | Custom 4-layer, 18 mm × 8 mm | Fits inside 20 mm earring post |

**Estimated BOM cost (qty 100):** ~$28 per unit

---

## BLE Protocol Specification

### Service & Characteristic UUIDs

| Item | UUID |
|------|------|
| Base UUID | `6E400001-B5A3-F393-E0A9-E50E24DCCA9E` |
| ZPP Service | `0x0001` (substituted into base) |
| ZPP Measurement Characteristic | `0x0002` |
| Properties | Notify only |
| Security | Open (no pairing required) |

### Notification Payload (4 bytes)

```
Offset  Size  Field            Description
──────  ────  ───────────────  ───────────────────────────────────────────
0       1 B   zpp_ratio_hi     ZPP ratio bits [15:8]
1       1 B   zpp_ratio_lo     ZPP ratio bits [7:0]
2       1 B   hb_index         Coarse Hb proxy: 255 = ~18 g/dL, 0 = ~4 g/dL
3       1 B   signal_quality   Contact quality 0–100; discard frame if < 30
```

**ZPP ratio:** `(zpp_ratio_hi << 8) | zpp_ratio_lo` gives a uint16 in raw sensor units (× 1000). The Python pipeline converts to calibrated µmol/mol via `0.85 × raw + 5.2`.

### Connection Parameters

| Parameter | Value |
|-----------|-------|
| Advertising (fast) | 100 ms interval, 30 s window |
| Advertising (slow) | 1000 ms interval, indefinite |
| Connection interval | 100–200 ms |
| Slave latency | 0 |
| Supervision timeout | 4 s |
| TX power | 0 dBm |
| Notify interval | ~2 minutes (driven by measurement timer) |

---

## Iron Deficiency Staging Thresholds (WHO)

| Stage | Name | ZPP (µmol/mol) | Hb (g/dL) | Colour | Clinical action |
|-------|------|:--------------:|:---------:|--------|----------------|
| 0 | Iron replete | < 40 | ≥ 12 | Green | None required |
| 1 | Depleted stores | 40–80 | ≥ 12 | Amber | Dietary review |
| 2 | Latent deficiency | 80–120 | ≥ 12 | Orange | Supplement + GP referral |
| 3 | Iron deficiency anaemia | > 120 | < 12 | Red | Urgent GP referral |

> **Note:** Stage 3 requires *both* elevated ZPP *and* low Hb. A high ZPP with normal Hb indicates pre-anaemic iron depletion (Stage 2), where intervention is most effective.

---

## Signal Processing Pipeline

```
BLE payload (4 bytes)
        │
        ▼
  decode_payload()       ← big-endian ZPP uint16 + quality byte
        │
  quality gate           ← discard if quality < 30
        │
  Kalman filter          ← Q=0.5, R=10  (iron status changes slowly)
        │
  calibrate()            ← zpp_cal = 0.85 × zpp_raw + 5.2
        │
  estimate_hb()          ← Hb = 18.5 - 2.4 × ln(zpp_cal + 1), clamped [4,18]
        │
  classify_stage()       ← WHO thresholds (see table above)
        │
  ZPPReading dataclass   ← consumed by dashboard / mobile app
```

---

## Repository Structure

```
zpp-earring/
├── firmware/src/
│   ├── main.c          Boot, scheduler, 2-min measurement timer
│   ├── zpp_sensor.c    AS7265x I2C driver, LED control, ZPP ratio
│   ├── zpp_sensor.h
│   ├── ble_service.c   Custom BLE GATT service, advertising, notify
│   └── ble_service.h
├── signal_processing/
│   └── pipeline.py     ZPPProcessor class — Kalman, calibration, staging
├── dashboard/
│   └── app.py          Streamlit dashboard — gauge, chart, stage badge
├── requirements.txt
└── README.md
```

---

## Setup & Build Instructions

### 1. Firmware (nRF52833)

**Prerequisites:**
- [nRF5 SDK 17.1.0](https://www.nordicsemi.com/Products/Development-software/nRF5-SDK)
- ARM GCC toolchain `arm-none-eabi-gcc >= 10.3`
- nRF Command Line Tools + `nrfjprog`
- J-Link debug probe (or DK board for initial bring-up)

```bash
# 1. Clone and place alongside SDK
export SDK_ROOT=/path/to/nRF5_SDK_17.1.0

# 2. Navigate to project Makefile (create from SDK template)
cd firmware

# 3. Build
make SDK_ROOT=$SDK_ROOT

# 4. Flash SoftDevice S140 (first time only)
nrfjprog --family NRF52 --program $SDK_ROOT/components/softdevice/s140/hex/s140_nrf52_7.3.0_softdevice.hex --sectorerase --verify

# 5. Flash application
nrfjprog --family NRF52 --program _build/zpp_earring.hex --sectorerase --verify --reset
```

**Key SDK config flags** (`sdk_config.h`):
```c
#define APP_TIMER_ENABLED 1
#define NRF_SDH_BLE_ENABLED 1
#define TWI_ENABLED 1
#define NRF_PWR_MGMT_ENABLED 1
```

---

### 2. Signal Processing (Python)

```bash
# Install dependencies
pip install -r requirements.txt

# Run standalone pipeline smoke-test
python signal_processing/pipeline.py
```

Expected output:
```
ZPP_raw= 30  cal=30.7  Hb=10.4 g/dL  Stage 0: Iron replete
ZPP_raw= 60  cal=56.2  Hb= 9.4 g/dL  Stage 1: Depleted stores
ZPP_raw=100  cal=90.2  Hb= 8.6 g/dL  Stage 2: Latent deficiency
ZPP_raw=140  cal=124.2 Hb= 8.0 g/dL  Stage 3: Iron deficiency anaemia
```

---

### 3. Dashboard (Streamlit)

```bash
# Install dependencies (same as above)
pip install -r requirements.txt

# Launch dashboard
streamlit run dashboard/app.py
```

Open `http://localhost:8501` in your browser.

**Demo modes:**
- Default: synthetic BLE stream (auto-generated, drifting ZPP trajectory)
- Sidebar slider: inject a fixed ZPP value to test all stage transitions
- CSV upload: provide a file with columns `zpp_raw, signal_quality`

**CSV format example:**
```csv
zpp_raw,signal_quality
35,85
42,90
78,88
115,75
145,82
```

---

## Power Budget

| State | Current | Duration | Energy/cycle |
|-------|---------|----------|-------------|
| Sleep (nrf_pwr_mgmt_run) | ~3 µA | ~119.8 s | 0.36 mC |
| Sensor integration (AS7265x) | ~12 mA | ~0.3 s | 3.6 mC |
| BLE notification TX | ~8 mA | ~5 ms | 0.04 mC |
| **Total per 2-min cycle** | — | 120 s | **~4 mC** |
| **Average current** | **~33 µA** | — | — |

**Estimated battery life (LIR1632, 35 mAh):** ~44 hours continuous monitoring.

---

## Regulatory & Clinical Notes

- This is a **research prototype** only. Not a CE/FDA-cleared medical device.
- ZPP fluorometry is an established clinical technique (WHO endorsed) but the
  earlobe optical path introduces geometric differences vs. whole-blood cuvette
  instruments (AVIV 206D). A clinical validation study with paired CBC draws
  is required before any diagnostic claims.
- All staging thresholds follow WHO 2011 "Serum ferritin concentrations for
  the assessment of iron status" guidelines.
