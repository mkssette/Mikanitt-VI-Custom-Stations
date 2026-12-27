# Multi-Station Setup, Bumpers, Ads, and Config

## Directory Layout

`<VISE folder>` is the launcher directory containing `vise_core.dll` and `plugins\` (for example, your Tequila / Tequila Native or VODKA runtime folder).

```text
<VISE folder>\
  plugins\
    Mikanitt-VI-Custom-Stations.asi
  VICustomStations\
    config.json                     (optional global settings)
    stock_stations.json             (auto-generated on launch; base-game station list)
    ads\                            (optional shared ads for stations with use_shared: true)
    stations\
      Kanitt-VI-Radio\
        metadata.json
        logo.png                    (optional; falls back to embedded default logo)
        songs\
        bumpers\                    (optional)
        ads\                        (optional)
      My-Station\
        metadata.json
        logo.png
        songs\
    merges\
      Flash-FM-Mix\
        metadata.json
        songs\
        bumpers\                    (optional)
```

Up to 90 active feeds are supported combined across standalone stations and base-game merges.

## Adding Multiple Stations

1. Create a folder under `VICustomStations\stations\`, for example `VICustomStations\stations\My-Station\`.
2. Create a `songs\` subfolder and add your audio files.
3. Optional: add a `logo.png` in the station folder.
4. Create `metadata.json` in the station folder:

```json
{
  "id": "my-station",
  "name": "My Station",
  "source": "local",
  "enabled": true,
  "shuffle": true,
  "volume": 1.0,
  "world_genre": "electronic",
  "world_share": 15,
  "logo": "logo.png",
  "songs_dir": "songs"
}
```

### `metadata.json` Fields

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `id` | string | folder name | Unique identifier used to hash the station. Lowercase ASCII, digits, `-`, `_`. |
| `name` | string | folder name | Display name shown on the radio wheel. |
| `source` | string | `"local"` | Audio source type (`"local"`). |
| `enabled` | bool | `true` | Set `false` to disable the station without removing files. |
| `shuffle` | bool | `true` | Shuffles track order on load and reshuffles when wrapping. |
| `volume` | number | `1.0` | Per-station gain multiplier (`0.0` to `2.0`). |
| `world_genre` | string | `"none"` | Genre for ambient NPC cars and world speakers (`"none"`, `"any"`, or a game radio genre such as `"pop"`, `"rock"`, `"electronic"`, `"latin"`, `"hiphop"`). |
| `world_share` | int | `0` | Weight (`0` to `100`) for how often ambient cars and world speakers select this station when `world_genre` is not `"none"`. |
| `logo` | string | `"logo.png"` | Relative path to the station PNG icon. |
| `songs_dir` | string | `"songs"` | Relative folder scanned recursively for audio files. |
| `tracks` | array | omitted | Optional explicit playlist overriding folder scan. Entries can be strings (`"track.mp3"`) or objects (`{"file": "track.mp3", "title": "Title", "artist": "Artist"}`). |

## Bumpers and Ads

Each station supports custom station IDs (`bumpers`) and commercial breaks (`ads`). If the folders are empty or absent, music plays continuously without breaks.

Place audio files in `<Station>\bumpers\`, `<Station>\ads\`, and optionally `VICustomStations\ads\` for shared commercials across stations.

```json
{
  "id": "kanitt-vi-radio",
  "name": "Kanitt VI Radio",
  "source": "local",
  "enabled": true,
  "shuffle": true,
  "volume": 1.0,
  "logo": "logo.png",
  "songs_dir": "songs",
  "bumpers": {
    "enabled": true,
    "dir": "bumpers",
    "every_songs": 2,
    "shuffle": true,
    "volume": 1.0,
    "hud_title": "",
    "hud_artist": ""
  },
  "ads": {
    "enabled": true,
    "dir": "ads",
    "use_shared": true,
    "every_songs": 4,
    "min_per_break": 1,
    "max_per_break": 2,
    "shuffle": true,
    "volume": 1.0,
    "hud_title": "",
    "hud_artist": ""
  }
}
```

### Bumper and Ad Options

- Set `"bumpers": false` or `"ads": false` as shorthand to disable either section.
- `dir`: relative folder inside the station directory.
- `every_songs`: number of songs played between bumpers or ad breaks (`0` disables scheduling).
- `min_per_break` / `max_per_break`: number of ads per break (`1` to `10`). When bumpers are enabled, a bumper plays after an ad break before returning to music.
- `use_shared`: when `true`, adds files from `VICustomStations\ads\` to the station's ad pool.
- `volume`: gain multiplier (`0.0` to `2.0`), multiplied by the station `volume`.
- `files`: optional explicit list (same format as `tracks`) to override folder scanning.
- `hud_title` / `hud_artist`: label shown on the radio wheel while the bumper or ad plays. Leave empty (`""`) to hide the song subtitle instead of showing filenames.

## Global Configuration (`VICustomStations\config.json`)

Optional file located at `VICustomStations\config.json`:

```json
{
  "master_boost_db": 0.0,
  "radio_clock": true,
  "world_mix_enabled": true
}
```

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `master_boost_db` | number | `0.0` | Master gain boost in dB (`-12.0` to `12.0`). |
| `radio_clock` | bool | `true` | Keeps stations advancing on a virtual clock while tuned away. |
| `world_mix_enabled` | bool | `true` | Global toggle for ambient NPC vehicle and world speaker station mixing. |
