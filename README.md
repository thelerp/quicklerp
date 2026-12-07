# quicklerp

A [Quickshell](https://git.outfoxxed.me/quickshell/quickshell) fork built for the [Lerp](https://github.com/thelerp/lerp) desktop. Not affiliated with Quickshell or outfoxxed.

It tracks upstream Quickshell releases and carries Lerp's runtime patches:

- Shared RHI render loop (`QS_SHARED_RHI=1`) sharing one GL context and `QSGRenderContext` across windows (`QS_SHARED_RC=0` to disable) with `NoVSync` + Wayland frame callbacks
- Idle memory trimming (`QS_MEM_TRIM=1`, `QS_PIXMAP_CACHE_KB`) after startup and popup close (QML GC, pixmap purge, and `jemalloc` decay)
- Deferred `QQmlComponent` creation in `LazyLoader` for `source` URLs, with `initialProperties` support
- Curated Qt plugin path override (`QS_QT_PLUGIN_ROOT`)
- Startup file-hash skip (`QS_NO_WATCH=1`) and QML disk cache support
- `maxFps` throttling and hidden-window pause on `ScreencopyView`
- Additional bug fixes (Hyprland IPC partial socket reads, null GL context guard in DMA-BUF texture teardown)

## Environment variables

| Variable | Effect |
| --- | --- |
| `QS_SHARED_RHI=1` | Share one `QRhi` across all windows |
| `QS_SHARED_RC=1` / `0` | Share one `QSGRenderContext` (atlas + glyph cache) across windows (default `1`) |
| `QS_MEM_TRIM=1` | Trim QML, pixmap, and `jemalloc` caches after startup and window hide/close |
| `QS_PIXMAP_CACHE_KB=<kb>` | Set `QPixmapCache` limit in KiB |
| `QS_QT_PLUGIN_ROOT=<dir>` | Override Qt plugin library paths before `QGuiApplication` init |
| `QS_NO_WATCH=1` | Skip startup file hashing and drop scanner buffers after load |
| `QS_MEM_STATS=1` | Log `jemalloc` stats and swapchain sizes on trim |
| `QS_MEM_CENSUS=1` | Log live `QQuickItem` class counts on trim |

## Build

```sh
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DDISTRIBUTOR="Lerp Runtime" \
    -DX11=OFF -DI3=OFF -DBUILD_TESTING=OFF
cmake --build build -j"$(nproc)"
```

Battle test (requires an active Wayland session):

```sh
./tests/run-shared-rhi-battle.sh ./build/src/quickshell
```

## Related repos

- [`lerp`](https://github.com/thelerp/lerp): Hyprland Lua config, themes, CLI helpers, installer, docs
- [`core`](https://github.com/thelerp/core): `LerpCore` QML services and C++ `SettingsCore` modules
- [`mac`](https://github.com/thelerp/mac): Quickshell desktop shell, Settings app, `LerpLock`, `LerpGreeter`
- [`greeter`](https://github.com/thelerp/greeter): Wayland greeter backend for `greetlerp` / `greetd`
- [`greetlerp`](https://github.com/thelerp/greetlerp): `greetd` fork with seamless `KD_GRAPHICS` VT handover
- [`hyprlerp`](https://github.com/thelerp/hyprlerp): Hyprland fork with Liquid Glass and desktop patches
- [`hyprdecor`](https://github.com/thelerp/hyprdecor): C++ window decoration plugin

## License

Based on [Quickshell](https://git.outfoxxed.me/quickshell/quickshell). `LGPL-3.0-only`, see [`LICENSE`](LICENSE).
