# Mikanitt VI Custom Stations

VISE `.asi` plugin for GTA VI (1.0.2.1 / `tequila-native.exe`) that adds custom local radio stations to the native radio wheel, supports per-station bumpers and ads, and merges custom tracks into base-game stations.

Audio runs through GTA VI's native radio engine. There is no external overlay or manual track-skip menu; custom stations follow native pause and in-game phone behavior.

## Requirements

- GTA VI 1.0.2.1 (`tequila-native.exe`)
- VISE (`vise_core.dll`, ABI 1.1+)

Supported audio formats: `.mp3`, `.wav`, `.flac`, `.ogg`, `.m4a`, `.aac`, `.mp4`, `.wma`.

## Installation

### Installer

1. Extract the release archive.
2. Run `install-Mikanitt-VI-Custom-Stations.bat`.
3. Confirm or enter your VISE `native` folder path (the directory containing `vise_core.dll`).

The installer copies `Mikanitt-VI-Custom-Stations.asi` into `plugins\` and creates the default `Kanitt-VI-Radio` layout under `VICustomStations\`.

### Manual

1. Copy `Mikanitt-VI-Custom-Stations.asi` to `<VISE native>\plugins\`.
2. Create `<VISE native>\VICustomStations\stations\Kanitt-VI-Radio\songs\`.
3. Add a `metadata.json` (and optional `logo.png`) in `<VISE native>\VICustomStations\stations\Kanitt-VI-Radio\`.

## Quick Start

1. Place audio files in `VICustomStations\stations\Kanitt-VI-Radio\songs\`.
2. Optional: replace `logo.png` in `Kanitt-VI-Radio\` with a custom PNG icon (otherwise the embedded default logo is used).
3. Launch `tequila-native.exe`, enter a vehicle, and select `Kanitt VI Radio` on the radio wheel.

Track titles and artists are read from file tags, or parsed from filenames formatted as `Artist - Title.ext`.

## Documentation

- [Multi-Station Setup, Bumpers, Ads, and Config](docs/STATIONS.md)
- [Base-Game Radio Merging and Station IDs](docs/MERGING.md)
