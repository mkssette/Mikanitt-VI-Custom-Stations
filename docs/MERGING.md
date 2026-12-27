# Base-Game Radio Merging

Merging mixes your own audio tracks into existing GTA VI radio stations without adding extra slots to the radio wheel. Stock DJ commentary, commercials, news, and station branding stay intact.

## Setup

1. Create a subfolder under `VICustomStations\merges\`, for example `VICustomStations\merges\Flash-FM-Mix\`.
2. Add a `songs\` subfolder with your audio files.
3. Create `metadata.json` inside the merge folder:

```json
{
  "id": "flash-fm-mix",
  "target_station": "0x89290E4E",
  "enabled": true,
  "shuffle": true,
  "volume": 1.0,
  "merge_chance": 50,
  "songs_dir": "songs",
  "bumpers": false,
  "ads": false
}
```

You can also place a merge folder under `VICustomStations\stations\` by setting `"target_station"`; any folder with a non-empty `"target_station"` is loaded as a merge instead of a new wheel station.

## Merge Options

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `target_station` | string | folder name (in `merges\`) | Base-game station to merge into. Accepts a hex hash from the table below, an internal station name, or the localized wheel name (case-insensitive). Using the hex hash works in every game language. |
| `merge_chance` | int | `50` | Percentage (`0` to `100`) that a base-game music track slot is replaced by a custom track. Set `100` to replace all music slots while keeping stock DJ lines and ads. |
| `shuffle` | bool | `true` | Shuffles custom tracks. |
| `volume` | number | `1.0` | Gain multiplier (`0.0` to `2.0`). |
| `bumpers` | bool/object | `true` (if folder has files) | Optional custom bumpers played before a merged track according to `every_songs`. |
| `ads` | bool/object | `false` | Disabled by default on merges so the base station keeps its own ads. |

## Runtime Behavior

- Clips shorter than 95 seconds (DJ talk, bumpers, news, commercials) are never replaced.
- While a merged custom track is playing, the radio wheel HUD displays your track's title and artist. When a stock song resumes, the HUD switches back to the base game's metadata.
- On launch, the plugin also writes `VICustomStations\stock_stations.json` with the live station list detected in your game.

## Base-Game Station IDs (GTA VI 1.0.2.1)

Use the `Hash (ID)` column in `target_station` for language-independent matching:

| Station | Hash (ID) |
| --- | --- |
| AfroBank FM | `0xF3992334` |
| Back Country Radio | `0xF2082835` |
| The Chamber 106.6 | `0x5869FB39` |
| Circoloco Records Radio | `0xE3D4F136` |
| Cocoteo FM | `0xA9A65866` |
| Dirty South Classics | `0xCBC02B72` |
| Emotion 98.3 | `0x6C585BEC` |
| Flash FM | `0x89290E4E` |
| Gloriana Blues Radio | `0xBD3EE99F` |
| Honey FM | `0xBD4F1E73` |
| Kaleidoscope FM | `0xEF31C3E4` |
| Leonida Jazz Radio | `0x0D1D1DEF` |
| Radio La Ola | `0x1E46DD6F` |
| Radio On-U | `0x2D31AB60` |
| Stockyard FM | `0xCBECB4F9` |
| Symphony FM | `0x52D5C2C4` |
| The WIPE | `0xCBCA9AA8` |
| VCRR | `0xA7E557A1` |
| Vice City FM | `0xF7AA5DA0` |
| V-Rock | `0xC93A6878` |
| WKTT | `0x8AA15692` |
| Worldwide FM | `0xACBC6409` |
