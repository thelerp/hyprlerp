# hyprlerp

A [Hyprland](https://github.com/hyprwm/Hyprland) fork built for the [Lerp](https://github.com/thelerp/lerp) desktop. Not affiliated with Hyprland or hyprwm.

It tracks upstream Hyprland and carries Lerp's compositor-side additions:

- **Floating-first windowing:** first-class `floating` layout, edge/corner snapping, paired split and 8-way border resize, native minimize, Show Desktop, modal stacking, and CSD margin cropping
- **Decorations & visual materials:** dynamic SSD/CSD negotiation with self-framed CSD detection, in-tree compositor titlebars and Genie minimize/restore (`src/render/decorations/titlebar/`), plus `lerp-blur-v1` and the Liquid Glass shader pass (`decoration.lerp_liquid.*`)
- **Overview, gestures & shell integration:** Mission Control and Exposé, scrubbable trackpad and hold/tap gestures, dock occlusion IPC, and extended Lua bindings
- **Renderer & frame pacing:** JIT vblank scheduling with explicit-sync fence timing, occlusion culling, cached blur/backdrop and FBO pools, async opacity/alpha probes, and shader caching
- **Session lifecycle & compatibility:** `xdg-session-management-v1` persistence, supervised lockscreen and dead-locker recovery, seamless greeter handover, in-session restart (`SIGUSR1`), and Wayland/XWayland protocol fixes

## Build

From the sibling [`lerp`](https://github.com/thelerp/lerp) repo (installs to `~/.local/share/lerp/hyprlerp`):

```sh
../lerp/compositor/build.sh
```

Or directly with CMake:

```sh
cmake -B build-lerp -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-lerp
```

Tests (`hyprland_gtests`):

```sh
cmake -B build-lerp-test -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON -DNO_UWSM=ON
cmake --build build-lerp-test --target hyprland_gtests -j"$(nproc)"
ctest --test-dir build-lerp-test --output-on-failure -R hyprland_gtests
```

## Related Repositories

- [`thelerp/lerp`](https://github.com/thelerp/lerp): Desktop engine (`Lerp.*` QML SDK, `SettingsCore`, `SysHelper`, greeter backend, `lerp-portal`, `lerp-up`, packaging, docs)
- [`thelerp/lerpkit`](https://github.com/thelerp/lerpkit): Pure C++23 desktop UI toolkit and standby pool runtime
- [`thelerp/aquamarine`](https://github.com/thelerp/aquamarine): Aquamarine fork used by `hyprlerp`
- [`thelerp/mac`](https://github.com/thelerp/mac): macOS-inspired Look implementing `look.toml`
- [`thelerp/quicklerp`](https://github.com/thelerp/quicklerp): Quickshell fork
- [`thelerp/greetlerp`](https://github.com/thelerp/greetlerp): `greetd` fork with opt-in seamless Wayland VT handover

## License

Based on [Hyprland](https://github.com/hyprwm/Hyprland) by Vaxry and contributors. `BSD-3-Clause`, see [`LICENSE`](LICENSE) and [`LICENSES/MIT-Hugeicons.txt`](LICENSES/MIT-Hugeicons.txt).
