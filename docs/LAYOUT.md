# Remote layouts

Set `DISPLAY_URL` (and, for Home Assistant's API, `DISPLAY_TOKEN`) in `include/secrets.h`. On every
wake the panel fetches that URL and draws the JSON it returns. Change the JSON and the panel picks it
up on its next wake, with no reflashing.

Preview a layout on your computer before you publish it:

```
python3 tools/preview_layout.py examples/weather-layout.json preview.png
```

## Where the JSON can come from

| Source | `DISPLAY_URL` | `DISPLAY_TOKEN` |
|---|---|---|
| Home Assistant template sensor (recommended) | `http://<ha>:8123/api/states/sensor.e_ink_display` | long-lived access token |
| Any static file (e.g. HA's `www` folder → `/local/…`) | `http://<ha>:8123/local/eink.json` | not needed |

For a Home Assistant state object, the layout is read from its `attributes`; a plain file is used
as is. `https://` works with certificate checks (Let's Encrypt, Google, DigiCert and Amazon roots
are built in: `include/common_ca.h`). Plain `http://` is fine on a trusted LAN.

Use a dedicated non-admin Home Assistant user for the token, and keep the token in `secrets.h`.

## Format

```json
{
  "refresh_minutes": 15,
  "background": "white",
  "elements": [
    { "type": "text", "x": 24, "y": 44, "font": "bold34", "text": "Friday, Nov 28" }
  ]
}
```

| Field | Meaning |
|---|---|
| `refresh_minutes` | Optional, 1–1440. Overrides `REFRESH_MINUTES` until the layout says otherwise. |
| `background` | `white` (default) or `black`. |
| `elements` | Drawn in order: later elements paint over earlier ones. |

The screen is 800 × 480 pixels, origin at the top left. Unknown element types and fields are ignored.
If the layout is identical to the last one drawn, the panel skips the e-ink refresh.

### Elements

| `type` | Fields |
|---|---|
| `text` | `x`, `y` (**baseline**), `text`, `font`, `align` (`left`, `center`, `right`: relative to `x`), `fit` (max width in px: steps down to smaller fonts until it fits), `color` |
| `rect` | `x`, `y` (top left), `w`, `h`, `fill` (true/false), `radius` (rounded corners), `width` (outline thickness), `color` |
| `line` | `x`, `y`, `x2`, `y2`, `width`, `color` |
| `circle` | `x`, `y` (centre), `r`, `fill`, `width`, `color` |

`color` is `black` (default) or `white`, so white text on a filled black `rect` works.

### Fonts

| `font` | Size | `fit` steps down to |
|---|---|---|
| `digits150` | Noto Sans Bold, 150 px: **digits, `-` and `°` only** | `bold46` |
| `bold46` | Noto Sans Bold 46 px | `bold34` |
| `bold34` | Noto Sans Bold 34 px | `bold24` |
| `bold24` | Noto Sans Bold 24 px | `medium18` |
| `medium24` | Noto Sans Medium 24 px (default) | `medium18` |
| `medium18` | Noto Sans Medium 18 px | (smallest) |

Text is printable ASCII plus `°`; other characters show as `?`. More sizes can be added with
`tools/makefont.py` (needs a reflash).

## Home Assistant

`examples/home-assistant/eink_display.yaml` is a trigger-based template sensor that builds the
weather screen from Home Assistant entities every 5 minutes. Edit the entity IDs at the top.
