"""
app.py — ZPP Earring Live Dashboard

Run with:  streamlit run dashboard/app.py

Layout:
  Sidebar  — Demo slider to inject a synthetic ZPP value; CSV uploader
  Left     — Real-time ZPP gauge (0-200, colour-coded by stage)
  Centre   — ZPP + Hb time-series chart (last 50 readings, threshold lines)
  Right    — Stage badge, Hb estimate, signal quality indicator

The dashboard can operate in two modes:
  1. Synthetic mode  — auto-generates readings using pipeline.generate_synthetic_stream
  2. CSV mode        — reads a CSV with columns [zpp_raw, signal_quality]

Requires: streamlit, plotly, pandas  (see requirements.txt)
"""

import sys
import os
import time
import struct
from collections import deque
from pathlib import Path

import pandas as pd
import plotly.graph_objects as go
import streamlit as st

# Allow running from repo root or from dashboard/
sys.path.insert(0, str(Path(__file__).parent.parent))
from signal_processing.pipeline import ZPPProcessor, generate_synthetic_stream, STAGE_THRESHOLDS

# ── Page config ───────────────────────────────────────────────────────────
st.set_page_config(
    page_title="ZPP Earring — Iron Status Monitor",
    page_icon="🩸",
    layout="wide",
)

# ── Colour palette (matches firmware stage definitions) ───────────────────
STAGE_COLOURS = {
    0: "#27AE60",   # Green  — replete
    1: "#F39C12",   # Amber  — depleted stores
    2: "#E67E22",   # Orange — latent deficiency
    3: "#E74C3C",   # Red    — iron deficiency anaemia
}

# ── Session state initialisation ──────────────────────────────────────────
if "processor"   not in st.session_state:
    st.session_state.processor    = ZPPProcessor()
if "zpp_history" not in st.session_state:
    st.session_state.zpp_history  = deque(maxlen=50)
if "hb_history"  not in st.session_state:
    st.session_state.hb_history   = deque(maxlen=50)
if "ts_history"  not in st.session_state:
    st.session_state.ts_history   = deque(maxlen=50)
if "synth_queue" not in st.session_state:
    st.session_state.synth_queue  = iter(generate_synthetic_stream(n=500))
if "last_reading" not in st.session_state:
    st.session_state.last_reading = None

proc: ZPPProcessor = st.session_state.processor

# ── Sidebar ───────────────────────────────────────────────────────────────
with st.sidebar:
    st.title("ZPP Earring")
    st.caption("Iron deficiency screening • non-invasive")
    st.divider()

    st.subheader("Demo controls")
    demo_zpp = st.slider(
        "Simulate ZPP input (µmol/mol)",
        min_value=0,
        max_value=200,
        value=60,
        step=1,
        help="Drag to inject a custom ZPP value into the pipeline.",
    )
    use_slider = st.toggle("Use slider value (override auto-stream)", value=False)

    st.divider()
    st.subheader("CSV upload")
    csv_file = st.file_uploader(
        "Upload readings CSV",
        type=["csv"],
        help="Columns required: zpp_raw (int), signal_quality (0-100)",
    )

    st.divider()
    if st.button("Reset Kalman filter"):
        proc.reset_filter()
        st.session_state.zpp_history.clear()
        st.session_state.hb_history.clear()
        st.session_state.ts_history.clear()
        st.session_state.last_reading = None
        st.success("Filter and history reset.")

    st.divider()
    st.subheader("Stage reference")
    for sid, label, colour, zpp_max, hb_min in STAGE_THRESHOLDS:
        st.markdown(
            f"<span style='color:{colour}'>■</span> **Stage {sid}** — {label}",
            unsafe_allow_html=True,
        )

# ── Acquire next reading ──────────────────────────────────────────────────
if csv_file is not None:
    # CSV mode: read entire file, replay row-by-row via session index
    if "csv_df" not in st.session_state or st.session_state.get("csv_name") != csv_file.name:
        st.session_state.csv_df   = pd.read_csv(csv_file)
        st.session_state.csv_idx  = 0
        st.session_state.csv_name = csv_file.name

    df  = st.session_state.csv_df
    idx = st.session_state.csv_idx % len(df)
    row = df.iloc[idx]
    reading = proc.process_raw(float(row["zpp_raw"]), int(row.get("signal_quality", 80)))
    st.session_state.csv_idx += 1

elif use_slider:
    # Slider override: inject a fixed synthetic value for demo
    reading = proc.process_raw(float(demo_zpp), quality=90)

else:
    # Default: consume from the synthetic stream
    try:
        payload = next(st.session_state.synth_queue)
    except StopIteration:
        st.session_state.synth_queue = iter(generate_synthetic_stream(n=500, seed=int(time.time())))
        payload = next(st.session_state.synth_queue)
    reading = proc.process_payload(payload)

# Append to rolling history if reading is valid
if reading is not None:
    st.session_state.last_reading = reading
    ts = pd.Timestamp.now()
    st.session_state.zpp_history.append(reading.zpp_calibrated)
    st.session_state.hb_history.append(reading.hb_estimate)
    st.session_state.ts_history.append(ts)

last = st.session_state.last_reading

# ── Header ────────────────────────────────────────────────────────────────
st.title("ZPP Earring — Iron Status Monitor")
st.caption("Non-invasive haemoglobin & iron deficiency assessment via earlobe fluorescence")
st.divider()

# ── Three-panel layout ────────────────────────────────────────────────────
col_gauge, col_chart, col_status = st.columns([1, 2, 1])

# ── LEFT: ZPP gauge ───────────────────────────────────────────────────────
with col_gauge:
    st.subheader("ZPP Ratio")
    st.caption("µmol/mol haem")

    if last is not None:
        gauge_colour = STAGE_COLOURS[last.stage]
        zpp_display  = last.zpp_calibrated

        fig_gauge = go.Figure(go.Indicator(
            mode="gauge+number",
            value=zpp_display,
            number={"suffix": " µmol/mol", "font": {"size": 18}},
            gauge={
                "axis": {"range": [0, 200], "tickwidth": 1},
                "bar":  {"color": gauge_colour, "thickness": 0.25},
                "steps": [
                    {"range": [0,   40],  "color": "#D5F5E3"},   # Stage 0 band
                    {"range": [40,  80],  "color": "#FDEBD0"},   # Stage 1 band
                    {"range": [80,  120], "color": "#FAD7A0"},   # Stage 2 band
                    {"range": [120, 200], "color": "#FADBD8"},   # Stage 3 band
                ],
                "threshold": {
                    "line":  {"color": "#C0392B", "width": 3},
                    "thickness": 0.75,
                    "value": 120,   # WHO stage 3 boundary
                },
            },
            title={"text": f"Stage {last.stage}"},
        ))
        fig_gauge.update_layout(height=280, margin=dict(t=40, b=20, l=20, r=20))
        st.plotly_chart(fig_gauge, use_container_width=True)
    else:
        st.info("Waiting for first valid reading…")

# ── CENTRE: Time-series chart ─────────────────────────────────────────────
with col_chart:
    st.subheader("ZPP & Hb over time")
    st.caption("Last 50 readings (≈ 100 min at 2-min interval)")

    ts_list  = list(st.session_state.ts_history)
    zpp_list = list(st.session_state.zpp_history)
    hb_list  = list(st.session_state.hb_history)

    if len(ts_list) > 1:
        fig_ts = go.Figure()

        # ZPP line
        fig_ts.add_trace(go.Scatter(
            x=ts_list, y=zpp_list,
            name="ZPP (µmol/mol)",
            line=dict(color="#3498DB", width=2),
            yaxis="y1",
        ))

        # Hb line on secondary axis
        fig_ts.add_trace(go.Scatter(
            x=ts_list, y=hb_list,
            name="Hb estimate (g/dL)",
            line=dict(color="#8E44AD", width=2, dash="dash"),
            yaxis="y2",
        ))

        # Stage threshold reference lines on ZPP axis
        fig_ts.add_hline(
            y=80, line_dash="dot", line_color="#E67E22",
            annotation_text="ZPP=80 (Stage 1/2)", annotation_position="top left",
        )
        fig_ts.add_hline(
            y=120, line_dash="dot", line_color="#E74C3C",
            annotation_text="ZPP=120 (Stage 2/3)", annotation_position="top left",
        )

        # Hb threshold line on secondary axis
        fig_ts.add_hline(
            y=12, line_dash="dash", line_color="#8E44AD",
            annotation_text="Hb=12 g/dL (anaemia threshold)",
            annotation_position="bottom right",
        )

        fig_ts.update_layout(
            height=320,
            margin=dict(t=20, b=40, l=50, r=50),
            yaxis  =dict(title="ZPP (µmol/mol)", range=[0, 220], side="left"),
            yaxis2 =dict(title="Hb (g/dL)",      range=[3, 20],  side="right",
                         overlaying="y", showgrid=False),
            legend =dict(orientation="h", yanchor="bottom", y=1.02),
            plot_bgcolor="#F8F9FA",
        )
        st.plotly_chart(fig_ts, use_container_width=True)
    else:
        st.info("Collecting readings — chart appears after 2 data points.")

# ── RIGHT: Stage badge + metrics ──────────────────────────────────────────
with col_status:
    st.subheader("Current status")

    if last is not None:
        badge_colour = STAGE_COLOURS[last.stage]

        # Stage badge
        st.markdown(
            f"""
            <div style="
                background:{badge_colour};
                border-radius:12px;
                padding:16px 12px;
                text-align:center;
                color:white;
                font-weight:bold;
                font-size:1.1rem;
                margin-bottom:12px;
            ">
                Stage {last.stage}<br>
                <span style="font-size:0.85rem;font-weight:normal;">
                    {last.stage_label}
                </span>
            </div>
            """,
            unsafe_allow_html=True,
        )

        # Hb estimate
        st.metric(
            label="Hb estimate",
            value=f"{last.hb_estimate:.1f} g/dL",
            delta=None,
            help="Derived from calibrated ZPP via log-linear regression.",
        )

        # ZPP calibrated
        st.metric(
            label="ZPP (calibrated)",
            value=f"{last.zpp_calibrated:.1f} µmol/mol",
        )

        # Signal quality bar
        q = last.signal_quality
        q_colour = "#27AE60" if q >= 70 else ("#F39C12" if q >= 40 else "#E74C3C")
        st.markdown("**Signal quality**")
        st.progress(q / 100)
        st.caption(f"{q}/100 — {'Good' if q >= 70 else 'Fair' if q >= 40 else 'Poor'} contact")

        if not last.valid:
            st.warning("Reading hit physiological clamp — verify sensor contact.")

    else:
        st.info("No valid reading yet.\nEnsure earring is in contact with earlobe.")

# ── Auto-refresh ──────────────────────────────────────────────────────────
# Rerun every 2 seconds to simulate the 2-minute BLE notify interval
# (compressed for demo; change to 120 for real-device deployment).
time.sleep(0.1)   # Brief pause to avoid spinning CPU at 100%
st.rerun()
