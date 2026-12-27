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

- **VISE Manager**: install the archive through VISE Manager, then launch the game once so the plugin automatically creates `VICustomStations\stations\Kanitt-VI-Radio\`.
- **Manual**: extract the archive directly into your launcher's VISE folder (the directory containing `vise_core.dll` and `plugins\`).

## Quick Start

1. Place audio files in `VICustomStations\stations\Kanitt-VI-Radio\songs\`.
2. Optional: add or replace `logo.png` in `Kanitt-VI-Radio\` with a custom PNG icon (otherwise the embedded default logo is used).
3. Launch GTA VI through Tequila / Tequila Native or VODKA, enter a vehicle, and select `Kanitt VI Radio` on the radio wheel.

Track titles and artists are read from file tags, or parsed from filenames formatted as `Artist - Title.ext`.

## Documentation

- [Multi-Station Setup, Bumpers, Ads, and Config](docs/STATIONS.md)
- [Base-Game Radio Merging and Station IDs](docs/MERGING.md)

## License

Licensed under the [PolyForm Strict License 1.0.0](LICENSE) (source-available for personal/noncommercial use; redistribution, modification, and derivative works are not permitted). Third-party libraries under `third_party/` remain subject to their respective licenses.
