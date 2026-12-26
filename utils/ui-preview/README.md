# UI preview (host, browser)

Runs AuxiliaryOS LVGL front ends as ordinary Linux programs and shows them in a
browser, without QEMU or a device. The real application code, LVGL, libgui,
theme and fonts are compiled with the host gcc; only the system around them is
replaced.

## Use

```sh
cd AuxiliaryOS
utils/ui-preview/dev.sh settings
# open http://127.0.0.1:8765/
```

`dev.sh` builds, serves, and on every saved `.c/.h/.css/.desktop` under `user/`,
`include/`, LVGL or this directory rebuilds and restarts; the page reloads by
itself. A failed build prints its errors and keeps waiting.

`dev.sh` listens on every interface (0.0.0.0) so the page can be opened from
another machine directly, which is much faster than a forwarded port. There is
no login: anyone who reaches the port can drive the apps, the Terminal app
included, which runs a shell on this host. `LOCAL=1 utils/ui-preview/dev.sh ...`
keeps it to loopback; running a `preview-APP` binary directly (as `shot.sh`
does) also stays on loopback unless `PREVIEW_BIND_ALL=1`.

More targets:

```sh
utils/ui-preview/dev.sh desktop-shell                                  # desktop, 1280x800 @ 160 dpi
utils/ui-preview/dev.sh desktop-shell --size 1080x2400 --dpi 420 -- --mode mobile
utils/ui-preview/dev.sh settings --size 1920x1080 --dpi 96
make -C utils/ui-preview            # build only; binaries in ../out/ui-preview/
```

Options before `--` belong to the preview:

| option | meaning |
| --- | --- |
| `--size WxH` | simulated output, default 1280x800 |
| `--dpi N` | output density reported to the app, default 160 |
| `--form-factor desktop\|tablet\|handheld` | form factor reported by the output |
| `--cutout X,Y,W,H[;...]` | panel cutouts, reported in the output's safe area and masked black |
| `--corner-radius R\|TL,TR,BR,BL` | rounded panel corners, reported and masked likewise |
| `--port N` | HTTP port, default 8765 (`PREVIEW_BIND_ALL=1` listens on all interfaces; `dev.sh` sets it unless `LOCAL=1`) |

### Warsaw panel

From [warsaw-panel-features.md](../../../docs/drivers/warsaw-panel-features.md):
1280×2772, 72.7×157.5 mm (447 dpi), corner radius 158 px, cutout
`Rect(605, 0 - 675, 152)` (Android's bounding rectangle, so the masked area is
larger than the camera hole itself).

```sh
utils/ui-preview/dev.sh desktop-shell --size 1280x2772 --dpi 447 \
	--cutout 605,0,70,152 --corner-radius 158 -- --mode mobile
```

The shell takes its cutout from its saved preferences, not from the output's
safe area. The preview has no saved preferences, so whenever they are loaded it
fills the cutout in from the first `--cutout`; a shell `--cutout` after `--`
alone would be lost on the shell's next preferences reload. Leave
`--form-factor` unset: `handheld` selects the shell's handheld (game) mode, and
from the physical size the shell already tells a phone.

Everything after `--` goes to the application unchanged (desktop-shell takes
`--mode`, `--theme`, `--dpi`, `--nav`, ...).

In the page: mouse is the pointer (click, drag, wheel), the keyboard goes to the
focused window, **Back** sends `KEY_BACK`, **PNG** saves the current frame,
**fit / 1:1** switch scaling. **fast** (on by default) fetches the output at
half resolution while it is fitted at 3/4 of its size or less, as a phone
output in a desktop window is; only the part of a frame that changed is sent,
gzipped (15-45 times smaller), so the page stays usable through a forwarded
port (VS Code Remote, SSH) of a few MB/s. The status line shows frames per
second, the time waiting on the preview, the time to receive and draw a frame,
and the bytes per second on the wire.

Headless check (used while developing this tool):

```sh
utils/ui-preview/shot.sh settings 640 255   # PNGs before and after a click, in /tmp
```

## How it works

- `preview.c` is a minimal window manager. Each window an app creates
  (`aux_lv_window_create` is renamed to `preview_window_create` at compile time)
  gets its own `window_fake` from `user/gui/tests/window-fake.c`; visible windows
  are composited by stacking order onto one output image. Browser input goes to
  the window under the pointer (or the one holding the press) with local
  coordinates. Output queries (`Caps`, dpi, form factor) are answered through
  `gui_window_output_set_transport`.
- Launching: the process you start is the host. When the shell starts an app,
  its `execv("/kifs/bin/NAME")` is redirected (`--wrap=execv`) to
  `preview-NAME`, which runs as a client: it connects to the host over an
  abstract unix socket, hands over each window's memfd buffer and state, and
  takes its input and placement from the host. The esysmgr session scope the
  shell asks for first is answered by the stub bus.
- `gui_wm_client_*` calls (task list, attach, activate, minimize, close, show
  desktop, send key, work area) are answered by the host from its window table.
  Placement follows `user/window-manager/manager.c`: on a phone an app fills the
  width between the status and navigation bars; on a desktop it is kept inside
  the work area the shell published. An app's own minimize (Back on its root
  page) is forwarded to the host, so the shell returns home as on the device.
- `server.c` serves `web/index.html`, `/frame` (RGBA, only when changed),
  `/ev` (input) and `/info` (restart detection).
- `stubs.c` is an empty ipcbus: calls fail with `ENOENT` as when the service is
  not running, subscriptions are accepted and never fire, shared memory is a
  real memfd. Applications therefore start on their built-in defaults.
- `remap.c` sends `/usr/share/auxiliaryos/...` and `/usr/share/icons/auxiliaryos/...`
  to `../out/ui-preview/root/`, where the build stages the `.desktop` files and
  `data/icons/*.svg` as the initramfs does.
- `imaged.c` stands in for the imaged service: `gui_image_client_attach` (wrapped
  at link time) resolves the icon with `gui_icon_path` and rasterises it with
  `gui_image_animation_load`, the same two calls `user/imaged/cache.c` makes.
- `shim.h` supplies the few AuxiliaryOS libc extras (`MIN`, `ARRAY_SIZE`,
  `memzero`, `uint128_t`, ...) on top of glibc. No production source is changed.

## Differences from the device

- No services: battery, network, notifications, configuration and the real
  window manager are absent. Saved preferences (`shell_prefs`) are not read;
  theme and mode come from defaults or command-line options.
- SVG icons render (nanosvg, as on the device). Raster decoding (PNG/JPEG/WebP
  via libimage) is stubbed, so raster pictures and wallpapers loaded from files
  do not appear.
- Rendering is LVGL's software renderer (as with `AUX_LV_GFX2D=0`); gfx2d/GPU
  paths are not exercised.
- Apps without a preview build do nothing when tapped (the host prints which).
  Built: every app with a desktop entry except calculator (its own script
  glue). lvgl-benchmark runs its scenes on the software renderer. xml-demo runs its
  JavaScript and Lua (QuickJS and Lua built for the host; no native C,
  WebAssembly or Python backends). uefi-dxe-load builds with 16-bit `wchar_t`
  for its own files, as on the device, but finds no UEFI runtime to list.
  boot-linux builds, but loading a kernel always fails.
- Windows have no frames, cannot be dragged or resized, and task previews
  (snapshots) are not provided.
- The Terminal app spawns a real program on the host (its backend uses
  `execvp`, which is not redirected): the shell you get is the host's.
- Restart and power off from the session menu are refused (`reboot` is wrapped);
  logout is off because the shell's session pid is its own.

## Adding an application

Apps with a desktop entry under `user/NAME/` are built automatically from
`user/NAME/*.c` with `main()` in `main.c` (`list-apps.sh` shows them). Sources
an app takes from elsewhere go in `app-NAME-sources +=`; an app built
differently defines in `Makefile`:

```make
app-NAME-sources := ...      # its sources except the one with the entry point
app-NAME-main    := ...      # the file holding the entry point
app-NAME-entry   := main     # entry function name (desktop-shell uses desktop_shell_main)
```

Unresolved symbols at link time usually mean one more bus call or AuxiliaryOS
libc function to stub in `stubs.c`.
