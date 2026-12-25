#!/usr/bin/env python3
"""Plot the thermostat's heating curves (boiler water temperature vs outdoor temperature).

Constants mirror esp32-wifi-thermostat.ino -- keep them in sync when tuning.

Usage:
    python3 -m venv .venv && .venv/bin/pip install plotly
    .venv/bin/python tools/plot_curves.py            # writes curves.html and opens it
    .venv/bin/python tools/plot_curves.py --no-open  # just write the file
"""

import argparse
import webbrowser
from pathlib import Path

import plotly.graph_objects as go

# --- Firmware constants ------------------------------------------------------------------
# Radiators (first floor): setpoint + CURVE_SLOPE * (setpoint - outdoor) + CURVE_OFFSET
CURVE_SLOPE = 1.3
CURVE_OFFSET = 12.0
MIN_WATER = 25.0  # overall clamp of the water setpoint
MAX_WATER = 60.0

# Floor (ground floor): FLOOR_BASE + FLOOR_SLOPE * (20 - outdoor) + FLOOR_OFFSET, clamped.
# FLOOR_OFFSET is set from Home Assistant at runtime; plotted at its default.
FLOOR_BASE = 25.0
FLOOR_SLOPE = 0.3
FLOOR_OFFSET = 0.0
FLOOR_MIN = 25.0
FLOOR_MAX = 40.0
FLOOR_OUTDOOR_CUTOFF = 16.0  # no floor demand at or above this outdoor temperature

MIXING_HEAD_CAP = 40.0  # thermostatic mixing head on the floor unit (manual setting)
# -------------------------------------------------------------------------------------------

RADIATOR_SETPOINTS = (18.0, 20.0, 21.0)
OUTDOOR = [x / 2 for x in range(-30, 41)]  # -15 .. 20 C in 0.5 C steps


def clamp(v: float, lo: float, hi: float) -> float:
    return max(lo, min(hi, v))


def radiator_curve(setpoint: float, outdoor: float) -> float:
    """Curve part only; the firmware adds a P trim (P = 7 * room error; integral disabled)."""
    return clamp(
        setpoint + CURVE_SLOPE * (setpoint - outdoor) + CURVE_OFFSET,
        MIN_WATER,
        MAX_WATER,
    )


def floor_curve(outdoor: float) -> float | None:
    if outdoor >= FLOOR_OUTDOOR_CUTOFF:
        return None  # no floor demand
    return clamp(FLOOR_BASE + FLOOR_SLOPE * (20.0 - outdoor) + FLOOR_OFFSET, FLOOR_MIN, FLOOR_MAX)


def build_figure() -> go.Figure:
    fig = go.Figure()

    # Clamp bands
    fig.add_hrect(
        y0=MIN_WATER,
        y1=MAX_WATER,
        fillcolor="#e45756",
        opacity=0.06,
        line_width=0,
        annotation_text="radiator range 25–60 °C",
        annotation_position="top left",
    )
    fig.add_hrect(
        y0=FLOOR_MIN,
        y1=FLOOR_MAX,
        fillcolor="#4c78a8",
        opacity=0.10,
        line_width=0,
        annotation_text="floor range 25–40 °C",
        annotation_position="bottom left",
    )

    reds = ["#f4a582", "#e45756", "#b2182b"]
    for sp, color in zip(RADIATOR_SETPOINTS, reds):
        fig.add_trace(
            go.Scatter(
                x=OUTDOOR,
                y=[radiator_curve(sp, t) for t in OUTDOOR],
                mode="lines",
                name=f"radiators, setpoint {sp:g} °C",
                line=dict(color=color, width=3),
                hovertemplate="outdoor %{x} °C → water %{y:.1f} °C<extra></extra>",
            )
        )

    fig.add_trace(
        go.Scatter(
            x=OUTDOOR,
            y=[floor_curve(t) for t in OUTDOOR],
            mode="lines",
            name="floor",
            line=dict(color="#4c78a8", width=3),
            connectgaps=False,
            hovertemplate="outdoor %{x} °C → water %{y:.1f} °C<extra></extra>",
        )
    )

    fig.add_hline(
        y=MIXING_HEAD_CAP,
        line_dash="dash",
        line_color="#4c78a8",
        annotation_text=f"floor mixing head cap ≈{MIXING_HEAD_CAP:g} °C",
        annotation_position="top right",
    )
    fig.add_vline(
        x=FLOOR_OUTDOOR_CUTOFF,
        line_dash="dot",
        line_color="#888",
        annotation_text=f"floor off ≥ {FLOOR_OUTDOOR_CUTOFF:g} °C outdoor",
        annotation_position="top",
    )

    fig.update_layout(
        title="Boiler water setpoint vs outdoor temperature<br>"
        "<sup>When radiators and floor both call: water = max(radiator, floor); "
        "the mixing head limits the floor side</sup>",
        xaxis_title="Outdoor temperature (°C)",
        yaxis_title="Boiler water setpoint (°C)",
        yaxis=dict(range=[15, 65]),
        hovermode="x unified",
        template="plotly_white",
        legend=dict(orientation="h", yanchor="bottom", y=-0.3),
    )
    return fig


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("-o", "--output", default="curves", help="output file")
    parser.add_argument("-f", "--format", default="png", help="output file format")
    parser.add_argument("--no-open", action="store_true", help="don't open the browser")
    args = parser.parse_args()

    out = Path(args.output).resolve()
    fmt = args.format
    print(f"{out=}")
    print(f"{fmt=}")
    if fmt == "html":
        build_figure().write_html(f"{out}.{fmt}", include_plotlyjs="cdn")
        if not args.no_open:
            webbrowser.open(out.as_uri())
    elif fmt == "png":
        build_figure().write_image(f"{out}.{fmt}", fmt)
    else:
        print(f"output format {fmt} not recognized.")
        exit(1)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
