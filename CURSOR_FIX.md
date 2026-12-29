# macOS RDP Cursor Shape Fix (`src/Cursor.cpp`)

## Problem
When connecting to KDE's `krdpserver` from macOS (reported by FreeRDP as `OS X platform Unspecified version`), the remote cursor stayed stuck as the default pointer and never changed shape (resize arrows, I-beam, hand, wait, etc.).

## Diagnostics
Server-side logging in `Cursor::update()` confirmed the entire Linux pipeline was already firing and returning success:
- KWin negotiated `SPA_META_Cursor` at `262192` bytes and emitted distinct cursor images when hovering over borders, text boxes, and links.
- `krdp` received `64x64` `QImage::Format_RGBA8888_Premultiplied` bitmaps with distinct hotspots (e.g. `(33,8)`, `(8,8)`, `(33,31)`, `(32,32)`).
- The client negotiated `FreeRDP_PointerCacheSize = 21` and `FreeRDP_LargePointerFlag = 3`.
- `updatePointer->PointerNew()` (`xorBpp = 32`, `lengthAndMask = 0`, `andMaskData = nullptr`, `lengthXorMask = 16384`) and the subsequent `PointerCached()` both returned `1`.

## Fix
In `src/Cursor.cpp` (commit [`616c4dd`](https://github.com/daveposh/krdp/commit/616c4dd)):
1. **Generate a 1-bpp bottom-up AND mask (`createAndMask`)**, padded to a 16-bit row boundary per MS-RDPBCGR (`((width + 15) / 16) * 2` bytes per row, setting bit `1` for `qAlpha == 0` pixels and `0` otherwise), and pass it via `lengthAndMask` / `andMaskData` in both `POINTER_NEW_UPDATE` and `POINTER_LARGE_UPDATE` (`512` bytes for a `64x64` cursor).
2. **Remove the redundant `PointerCached` call** immediately after `PointerNew` / `PointerLarge`, since both already activate the newly uploaded pointer.

## Environment Tested
- **OS:** CachyOS Linux (KDE Plasma Wayland)
- **Packages:** `krdp 6.8.4-1.1`, `kwin 6.8.4-3.1`, `kpipewire 6.8.4-1.1`, `freerdp 2:3.33.1-2.1`, `qt6-base 6.12.1-2`
- **Virtual output:** `3472x2176@60` (`Scale: 2`)
- **Client:** macOS RDP client (`OS X platform Unspecified version`)

## Note
Both changes are bundled together in this commit and both conform to MS-RDPBCGR; they have not yet been bisected individually to determine whether one or both are strictly required by the macOS client.

## Build & Run Locally (Systemd User Override)
To run the patched server without overwriting `/usr/` files owned by `pacman`:

```bash
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j$(nproc)
```

Create `~/.config/systemd/user/app-org.kde.krdpserver.service.d/override.conf`:
```ini
[Service]
Environment=LD_LIBRARY_PATH=/path/to/build/bin
ExecStart=
ExecStart=/path/to/build/bin/krdpserver
```

Then reload and restart:
```bash
systemctl --user daemon-reload
systemctl --user restart app-org.kde.krdpserver.service
```

## Reverting
Once upstream `krdp` includes this fix:
```bash
rm ~/.config/systemd/user/app-org.kde.krdpserver.service.d/override.conf
systemctl --user daemon-reload
systemctl --user restart app-org.kde.krdpserver.service
```

## Upstream Note
`KDE/krdp` on GitHub is a read-only mirror of KDE's GitLab (`https://invent.kde.org/plasma/krdp`). Direct patch URL:
- https://github.com/daveposh/krdp/commit/616c4dd.patch
