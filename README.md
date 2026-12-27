# Mikanitt VI Custom Stations

VISE `.asi` plugin for GTA VI (1.0.2.1) that adds custom local radio stations to the native radio wheel, supports per-station bumpers and ads, and merges custom tracks into base-game stations.

Audio runs through GTA VI's native radio engine. There is no external overlay or manual track-skip menu; custom stations follow native pause and in-game phone behavior.

## Requirements and Supported Launchers

- GTA VI (1.0.2.1)
- VISE
- Any launcher compatible with VISE mods. Tested on:
  - Tequila / Tequila Native
  - VODKA

Supported audio formats: `.mp3`, `.wav`, `.flac`, `.ogg`, `.m4a`, `.aac`, `.mp4`, `.wma`.

## Installation

### Installer

1. Extract the release archive.
2. Run `install-Mikanitt-VI-Custom-Stations.bat`.
3. Confirm or enter your launcher's VISE folder path (the directory containing `vise_core.dll`).

The installer copies `Mikanitt-VI-Custom-Stations.asi` into `plugins\` and creates the default `Kanitt-VI-Radio` layout under `VICustomStations\`.

### Manual

1. Copy `Mikanitt-VI-Custom-Stations.asi` to `<VISE folder>\plugins\`.
2. Create `<VISE folder>\VICustomStations\stations\Kanitt-VI-Radio\songs\`.
3. Add a `metadata.json` (and optional `logo.png`) in `<VISE folder>\VICustomStations\stations\Kanitt-VI-Radio\`.

## Quick Start

1. Place audio files in `VICustomStations\stations\Kanitt-VI-Radio\songs\`.
2. Optional: replace `logo.png` in `Kanitt-VI-Radio\` with a custom PNG icon (otherwise the embedded default logo is used).
3. Launch GTA VI through Tequila / Tequila Native or VODKA, enter a vehicle, and select `Kanitt VI Radio` on the radio wheel.

Track titles and artists are read from file tags, or parsed from filenames formatted as `Artist - Title.ext`.

## Documentation

- [Multi-Station Setup, Bumpers, Ads, and Config](docs/STATIONS.md)
- [Base-Game Radio Merging and Station IDs](docs/MERGING.md)
