# AI Control API

This fork can expose a **local-only** HTTP API so an assistant on the same Windows PC can drive the running Snapmaker Orca window and read results.

The API is **off by default**. It listens on **127.0.0.1 only**. Every request must include a token header.

The existing OAuth/login HTTP server is unchanged. This API uses a separate listener.

## Turn it on

1. Start Snapmaker Orca.
2. Open **Preferences**.
3. Enable **Enable local AI control API**.
4. Leave the port at **13640** unless that port is already taken.
5. Copy the token shown in Preferences.

The token is stored in the app config as `ai_control_api_token`. Regenerating it invalidates the previous token.

Config keys:

| Key | Default | Meaning |
| --- | --- | --- |
| `ai_control_api_enabled` | `false` | Turns the listener on |
| `ai_control_api_port` | `13640` | Port on `127.0.0.1` |
| `ai_control_api_token` | generated | Required request token |
| `debug_gateway_proxy` | `false` | When `1`, Device pages load through a local logging proxy |

## Authentication

Send the token on every request, including `GET`:

```http
X-AI-Control-Token: <token>
```

`Authorization: Bearer <token>` is also accepted.

Missing or wrong tokens return HTTP 401.

Base URL:

```text
http://127.0.0.1:13640
```

All bodies are JSON. Successful responses include `"ok": true`. Failures include `"ok": false` and an `"error"` string.

GUI and model actions run on the wx main thread. If a modal dialog is open, the API returns the dialog instead of hanging behind it.

## Safety: never start a print unless the bed is confirmed clear

**An AI must never start a real print unless the owner has confirmed the print bed is clear.**

- `POST /v1/print/send` only uploads or prepares the job. It **never** starts printing.
- Starting a print is a separate call: `POST /v1/print/start`.
- That call is rejected unless the body contains `"confirm_start_print": true`.
- Even then, the slicer shows a confirmation dialog. A person at the PC must click **Bed is clear, start print**. If they cancel, the print does not start.

Do not treat a successful send as a started print.

## Endpoints

### `GET /v1/status`

Reports app version, whether a project is loaded, current presets, and slice state.

```bash
curl -s http://127.0.0.1:13640/v1/status -H "X-AI-Control-Token: $TOKEN"
```

```json
{
  "ok": true,
  "app": "Snapmaker Orca",
  "version": "2.5.0",
  "project_loaded": true,
  "project_name": "cube",
  "printer_preset": "Snapmaker U1 0.4 nozzle",
  "process_preset": "0.20mm Standard @U1",
  "filament_presets": ["Generic PLA", "Generic PLA", "Generic PLA", "Generic PLA"],
  "slicing": false,
  "slice_done": true,
  "current_plate": 0,
  "plate_count": 1
}
```

### `POST /v1/project/open`

Opens a local `.3mf`, `.stl`, `.step`, `.stp`, or `.obj` file.

```json
{ "path": "C:\\models\\cube.3mf", "replace": true, "on_unsaved": "ask" }
```

`replace` defaults to `true` and starts a new project first.

`on_unsaved` defaults to `ask`. If the current project or presets have unsaved changes, `ask` does not open the file and does not wait on the dialog. It returns HTTP 409 with `blocked_by_dialog` and the dialog contents, including the unsaved-changes table when presets are modified. `discard` drops those unsaved changes and opens the file. `save` saves the current project first, then opens the file. Preset changes still need a GUI save, or `discard`.

### `GET /v1/dialogs`

Lists modal dialogs that are open. Each dialog has `id`, `content_hash`, `title`, `messages`, `tables`, `checkboxes`, and `buttons`. An unsaved-changes table uses rows of `{group, setting, old_value, new_value}`.

If a modal is open, other API calls return promptly with HTTP 409 and `blocked_by_dialog` instead of waiting behind the dialog.

### `POST /v1/dialogs/{id}/respond`

Clicks one button, but only after that dialog was read with `GET /v1/dialogs`.

```json
{ "button": "Discard", "content_hash": "hash-from-get" }
```

The `content_hash` must match the dialog that was read. Dialogs about sending or starting a print are reported and never clicked. This endpoint never starts a print.

### `POST /v1/project/save`

Saves the project as `.3mf`, using the same export as File > Save / Save As. The file includes meshes, modifier volumes, and project settings.

```json
{ "path": "C:\\models\\cube-saved.3mf" }
```

If `path` is omitted, the current project filename is used. A new `path` is Save As.

### `POST /v1/project/export`

Same as save, but does not change the current project filename.

```json
{ "path": "C:\\models\\cube-export.3mf" }
```

### `GET /v1/objects` or `GET /v1/project`

Lists plates and objects, including size, position, and filament/extruder (1 to 4).

```json
{
  "ok": true,
  "plates": [{ "index": 0, "name": "", "object_ids": [0], "sliced": true }],
  "objects": [{
    "id": 0,
    "name": "cube.stl",
    "plate": 0,
    "extruder": 1,
    "size_mm": { "x": 20.0, "y": 20.0, "z": 20.0 },
    "position": { "x": 128.0, "y": 128.0, "z": 10.0 },
    "parts": [{ "index": 0, "name": "cube.stl", "type": "ModelPart", "extruder": 1 }]
  }]
}
```

### `POST /v1/objects/{id}/extruder`

```json
{ "extruder": 2 }
```

### `POST /v1/objects/{id}/parts/{part}/extruder`

```json
{ "extruder": 3 }
```

### `GET /v1/filaments`

```json
{
  "ok": true,
  "filaments": [
    { "slot": 1, "preset": "Generic PLA", "type": "PLA", "color": "#FFFFFF" },
    { "slot": 2, "preset": "Generic PLA", "type": "PLA", "color": "#000000" },
    { "slot": 3, "preset": "Generic PLA", "type": "PLA", "color": "#FF0000" },
    { "slot": 4, "preset": "Generic PLA", "type": "PLA", "color": "#00FF00" }
  ]
}
```

### `POST /v1/filaments/{slot}`

`slot` is 1 to 4. Any of `preset`, `type`, or `color` may be sent.

```json
{ "preset": "Generic PLA", "type": "PLA", "color": "#F5F5F5" }
```

### `POST /v1/objects/{id}/transform`

Uniform scale:

```json
{ "scale": 1.2 }
```

Exact size in millimetres:

```json
{ "size_mm": { "x": 30, "y": 30, "z": 15 } }
```

Rotate in degrees. Default is relative. Set `"absolute_rotation": true` to replace the current rotation.

```json
{ "rotate_deg": { "z": 90 } }
```

### `GET /v1/objects/{id}/volumes`

Lists every volume on the object, including model parts. `bbox` is in the same coordinates as the object `position`.

```json
{
  "ok": true,
  "object_id": 0,
  "volumes": [
    {
      "index": 0,
      "name": "cube.stl",
      "type": "normal_part",
      "bbox": { "min": { "x": 118, "y": 118, "z": 0 }, "max": { "x": 138, "y": 138, "z": 20 } }
    }
  ]
}
```

### `POST /v1/objects/{id}/volumes`

Adds a modifier the same way as right-click **Add support blocker**: the object list and 3D view refresh, and the slice is invalidated.

`type` is `support_blocker`, `support_enforcer`, `negative`, or `modifier`.

Primitive:

```json
{
  "type": "support_blocker",
  "shape": "box",
  "center_mm": { "x": 128, "y": 128, "z": 10 },
  "size_mm": { "x": 12, "y": 12, "z": 8 },
  "rotate_deg": { "z": 0 },
  "name": "left blocker"
}
```

`shape` is `box`, `cylinder`, or `sphere`. For a box, `size_mm` is the full width, depth, and height. For a cylinder, `size_mm.x` is the diameter and `size_mm.z` is the height. For a sphere, `size_mm.x` is the diameter. `center_mm` uses the same coordinates as the object `position`. `rotate_deg` and `name` are optional.

Mesh:

```json
{ "type": "support_enforcer", "stl_path": "C:\\models\\enforcer.stl" }
```

If `center_mm` is omitted for an STL, the mesh keeps the same relative placement the slicer uses when loading a modifier. If `center_mm` is present, the mesh is centred on that point.

### `DELETE /v1/objects/{id}/volumes/{index}`

Removes a non-model volume. Model parts are rejected.

### `POST /v1/objects/{id}/support_paint`

Paints support blocking or enforcement on model-part facets whose centres lie inside `box_mm`.

```json
{
  "mode": "block",
  "box_mm": {
    "min": { "x": 120, "y": 120, "z": 0 },
    "max": { "x": 130, "y": 130, "z": 5 }
  }
}
```

`mode` is `block` or `enforce`.

### `POST /v1/arrange`

Starts auto-arrange for the current plate.

### `POST /v1/orient`

Starts auto-orient. Optional body: `{ "object_id": 0 }`.

### `GET /v1/presets?type=process|filament|printer`

Lists presets for one type. Each item has `name`, `group` (`system`, `user`, or `ai`), `compatible`, and `selected`. Filament items also include `selected_slots`.

AI presets are normal user presets stored in the user preset folder, marked with `ai_preset = 1` in the preset `.info` file. The dropdowns show them in a section labelled **AI presets** at the very bottom, below User presets and System presets.

### `POST /v1/presets/select`

Switches the active preset the same way the GUI dropdown does, and refreshes the on-screen combo boxes.

```json
{ "type": "filament", "name": "Generic PLA", "slot": 2 }
```

`slot` is required for filament presets and is 1 to 4. Unsaved edits on that preset tab are discarded so the request cannot hang on a save dialog.

### `POST /v1/presets/save`

Saves the current edited settings as a preset, like the GUI save button, and selects it.

```json
{ "type": "process", "name": "My AI process", "group": "ai", "overwrite": false }
```

`group` is `user` or `ai`. System presets cannot be overwritten.

### `DELETE /v1/presets/{type}/{name}`

Deletes a preset only when its group is `ai`. User and system presets are rejected. URL-encode the name if it contains spaces.

### `POST /v1/view`

Switches the main tab.

```json
{ "tab": "preview" }
```

`tab` is `prepare` or `preview`.

### `GET /v1/preview/layers`

Switches to Preview if needed and returns the vertical layer slider state. Layer indexes are 0-based.

```json
{
  "ok": true,
  "layer_count": 120,
  "current_top": 119,
  "current_bottom": 0,
  "current_top_z_mm": 24.0,
  "current_bottom_z_mm": 0.2,
  "z_heights": [0.2, 0.4]
}
```

### `POST /v1/preview/layer`

Switches to Preview and moves the layer slider so the on-screen preview shows that range.

```json
{ "top": 40, "bottom": 0 }
```

Or jump to the closest layer for a height:

```json
{ "z_mm": 8.2 }
```

If `bottom` is omitted, the current bottom stays in place. `bottom` cannot be above `top`.

### `GET /v1/preview/screenshot`

Switches to Preview, redraws the current canvas, and returns a PNG of what is shown. The default response body is the PNG (`Content-Type: image/png`). Pass `?format=json` to get JSON with `png_base64`, `width`, and `height` instead.

### `GET /v1/supports`

Reads support settings such as `enable_support`, `support_type`, `support_threshold_angle`, `support_on_build_plate_only`, and `support_critical_regions_only`.

### `POST /v1/supports`

```json
{
  "enable_support": true,
  "support_type": "tree(auto)",
  "support_threshold_angle": 30,
  "support_on_build_plate_only": false,
  "support_critical_regions_only": true
}
```

Setting changes go through the Process tab: the edited preset is marked modified, and the Process widgets refresh so the on-screen controls match. If a key has no effect under the current settings, the response still succeeds and includes a `warnings` list. For example, `support_critical_regions_only` applies to `normal(auto)` and `tree(auto)` supports. When it is on, support is kept only for cantilevers, sharp tails, fully floating islands, and painted enforcers.

### `GET /v1/settings`

Reads the process-setting allowlist: layer height, infill, walls, brim, and the support keys. Pass `?keys=layer_height,wall_loops` to read specific keys.

### `POST /v1/settings`

```json
{
  "layer_height": 0.2,
  "sparse_infill_density": "15%",
  "wall_loops": 3,
  "brim_type": "outer_only"
}
```

Keys outside the allowlist are rejected. Use `/v1/config` for other known keys. The allowlist includes `support_critical_regions_only`. A successful write can include `warnings` when a key is hidden or unused under the current settings.

### `GET /v1/config/{key}`

### `POST /v1/config`

Generic get/set with validation against the slicer's config definitions.

```json
{ "layer_height": 0.16, "enable_support": false }
```

Or:

```http
POST /v1/config/layer_height
{ "value": 0.16 }
```

Unknown keys, invalid enum values, and out-of-range numbers are rejected. Like `/v1/settings`, a successful write refreshes the Process tab and may return `warnings`.

### `POST /v1/slice`

Slices the current plate. By default the request waits until slicing finishes.

```json
{ "plate": 0, "all_plates": false, "wait": true, "timeout_sec": 1800, "show_preview": true }
```

The slice uses the same setup as the GUI Slice button, then switches to Preview unless `"show_preview": false`. Set `"all_plates": true` to slice every plate in order. Set `"wait": false` to return immediately and poll `GET /v1/slice`.

### `GET /v1/slice`

Returns estimated time, filament use per extruder, warnings/errors, and the G-code path.

```json
{
  "ok": true,
  "slicing": false,
  "current_plate": 0,
  "plates": [{
    "plate": 0,
    "sliced": true,
    "ready_for_print": true,
    "estimated_time": "12m 4s",
    "filament_used_g": 4.2,
    "filament_used_mm": 1400.5,
    "filament_per_extruder": [{ "extruder": 1, "used_mm": 1400.5 }],
    "warnings": [],
    "errors": [],
    "gcode_path": "C:\\Users\\...\\plate_1.gcode"
  }]
}
```

### `POST /v1/gcode/export`

```json
{ "path": "C:\\prints\\cube.gcode", "plate": 0 }
```

### `GET /v1/debug/gateway_log`

Returns the last 200 wx-bridge and gateway messages. `channel` is `bridge`, `gateway`, or `gateway_page`. `direction` is `in` for messages received by Orca and `out` for messages Orca sent. JSON-RPC rows also include `id` and `method` when those fields are present. Gateway websocket frames are logged at the socket, so every request id from Orca's gateway client is recorded. This endpoint is read-only and does not wait on the GUI thread.

After a printer connects, Orca's own client sends `query.device.current`, then `query.device.objects`, then `action.device.watch`. The objects request is the id that sits between the current-device queries and the watch request.

Set `debug_gateway_proxy=1` in `Snapmaker_Orca.conf` and restart Orca to record the Device page's own gateway traffic. The page is then loaded through `127.0.0.1` on a local proxy port, and those WebSocket frames are stored with `channel` `gateway_page`.

### `GET /v1/devices`

Lists bound and known printers even before a connection is open. Each entry includes `name`, `id` / `sn`, and online state when the Snapmaker control service or the device manager knows it.

### `POST /v1/devices/select`

Selects a printer the same way as clicking it in the Device tab, switches the GUI to that device, and waits until the gateway is connected.

```json
{ "name": "ForHead" }
```

`id` or `sn` can be used instead of `name`. Optional `timeout_sec` defaults to 20. Optional `type` is `LAN` or `WAN`.

The connect call switches to the Device tab and sends `action.device.connect` on the gateway websocket. The params include `sn`, `type`, `link_mode`, and the list fields `deviceId`, `userId`, `isBind`, and `productId` when `query.device.list` provides them. It then waits until the gateway reports the printer connected.

```json
{ "name": "ForHead", "type": "WAN" }
```

### `POST /v1/devices/{id}/connect`

Same as select, using the device id or serial number from the path. The body may include `type` and `timeout_sec`.

### `GET /v1/camera`

Returns whether the printer camera stream is on. This only reads connection state. If no printer is connected, it returns `on: false` and `connected: false`.

### `POST /v1/camera`

Turns the camera stream on or off. This is the only printer-side change these endpoints make.

```json
{ "on": true }
```

### `POST /v1/camera/snapshot`

### `GET /v1/devices/{id}/camera/snapshot`

Turns the camera on if it was off, waits for a usable JPEG frame, saves it, and turns the camera back off if it was off before. The frame URL comes from `camera.start_monitor` when the printer returns one. If that frame cannot be read, the snapshot also tries the LAN URL `http://<printer-ip>/server/files/camera/monitor.jpg`. Encrypted frames are decrypted the same way the Device page does: PBKDF2 key and IV from the printer serial plus the `pw` and hex `salt` returned by `camera.start_monitor`, then AES-256-CBC after skipping the first 16 bytes. A failed snapshot error includes the frame length, content type, first bytes, and which key source was tried. Returns `snapshot_path` and `snapshot_time`.

Right after the camera starts, the printer can return a small all-black JPEG while the sensor warms up. The snapshot decodes each frame and retries for up to 20 seconds until a frame has real brightness. If only black frames arrive, the black frame is still saved and the response includes `snapshot_path` plus `snapshot_error` or HTTP 504 with `"camera warming up, only black frames"`. The camera is still turned back off if it was off.

### `GET /v1/print/status`

Optional query: `?device_id=...&auto_connect=1&snapshot=1`

Returns a compact `summary` with filename, state, progress (`virtual_sdcard.progress`), `current_layer` / `total_layer`, `print_duration`, remaining time, `estimated_total` when known, and temperatures. Remaining time is computed from the sliced estimate, the printer file metadata `estimated_time`, layer progress, or print progress. The printer's own remaining-time value is used only when none of those are available.

`auto_connect=1` selects the last or only known printer when none is connected.

`snapshot=1` runs the same camera on, grab, restore-off flow and adds `snapshot_path` and `snapshot_time`. Black warm-up frames are retried for up to 20 seconds. If the camera fails, or only black frames arrive, the status is still returned with `snapshot_error`. A black-frame timeout also includes the saved `snapshot_path`.

These endpoints never send, start, pause, resume, or stop a print, and they never change printer settings.

### `POST /v1/print/send`

Uploads or prepares the sliced job on the existing Snapmaker/U1 connection path. **This never starts a print.**

```json
{ "device_id": "optional-device-id", "filename": "optional-name.gcode" }
```

If `confirm_start_print` is sent here, the request is rejected. Use `/v1/print/start` instead.

The upload name defaults to the same name Orca's Send/Print dialog builds from the project or plate, filament, and print time. Optional `filename` overrides that name. Unsupported characters are removed, and the response includes the final `filename`.

For a U1, this opens the existing **upload** preprocessing page (`send` page), not the print page.

```json
{
  "ok": true,
  "upload_only": true,
  "print_started": false,
  "filename": "Chair Back B_PLA_2h2m.gcode",
  "note": "The job was prepared/uploaded only. Printing was not started."
}
```

### `POST /v1/print/start`

Starts a print only after both of these happen:

1. The request body contains `"confirm_start_print": true`.
2. A person clicks **Bed is clear, start print** in the slicer dialog.

```json
{ "confirm_start_print": true, "device_id": "optional-device-id", "filename": "optional-name.gcode" }
```

Optional `filename` uses the same default and sanitizing as `/v1/print/send`. The response includes the final `filename`.

If the flag is missing, the API returns HTTP 400 and does not show a start flow.

If the person cancels the dialog, the API returns HTTP 403 and the print does not start.

After confirmation, the existing Snapmaker print preprocessing page is opened. The print still does not start from the HTTP request alone.

## Headless status mode

`--ai-headless` and `--ai-monitor` start Orca with no visible main window. Splash, first-run, update, and login dialogs are skipped. The AI Control API starts even if the Preferences checkbox is off, using the stored port and token. The Snapmaker gateway and the saved account session start from the datadir, and the current or first bound printer is connected with `action.device.connect`. The Device webview is not created.

In this mode only these endpoints are available:

- `GET /v1/status` and `GET /v1`
- `GET /v1/devices`
- `GET /v1/print/status`, including `snapshot=1`
- `GET /v1/camera`
- `POST /v1/camera/snapshot`
- `GET /v1/devices/{id}/camera/snapshot`
- `GET /v1/debug/gateway_log`
- `POST /v1/shutdown`

Every other endpoint returns HTTP 403 `{"error":"not available in headless mode"}`.

`POST /v1/shutdown` exits the process with no save prompt.

The 3D window is created but never shown. Close any normal Orca window first if you want this process to own the printer connection. Headless mode skips the single-instance handoff so it can start beside a closed GUI.

PowerShell:

```powershell
$exe = "C:\path\to\Snapmaker_Orca.exe"
Start-Process -FilePath $exe -ArgumentList "--ai-headless"
# Wait until the API is listening. Token is ai_control_api_token in the datadir config.
$token = "paste-token-here"
$headers = @{ "X-AI-Control-Token" = $token }
Invoke-RestMethod -Uri "http://127.0.0.1:13640/v1/print/status" -Headers $headers
Invoke-RestMethod -Uri "http://127.0.0.1:13640/v1/print/status?snapshot=1" -Headers $headers
Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:13640/v1/shutdown" -Headers $headers
```

## Example session

```bash
TOKEN=...   # from Preferences
curl -s http://127.0.0.1:13640/v1/status -H "X-AI-Control-Token: $TOKEN"
curl -s http://127.0.0.1:13640/v1/project/open -H "X-AI-Control-Token: $TOKEN" -H "Content-Type: application/json" -d "{\"path\":\"C:\\\\models\\\\cube.stl\"}"
curl -s http://127.0.0.1:13640/v1/slice -H "X-AI-Control-Token: $TOKEN" -H "Content-Type: application/json" -d "{\"wait\":true}"
curl -s http://127.0.0.1:13640/v1/print/send -H "X-AI-Control-Token: $TOKEN" -H "Content-Type: application/json" -d "{}"
# Only after the owner is ready, and only with a person at the PC:
curl -s http://127.0.0.1:13640/v1/print/start -H "X-AI-Control-Token: $TOKEN" -H "Content-Type: application/json" -d "{\"confirm_start_print\":true}"
```
