# hyprlerp

A [Hyprland](https://github.com/hyprwm/Hyprland) fork built for the [Lerp](https://github.com/thelerp/lerp) desktop. Not affiliated with Hyprland or hyprwm.

It tracks upstream Hyprland releases and carries Lerp's compositor-side patches:

- Compositor Liquid Glass shader pass (`decoration.lerp_liquid.*`)
- Floating window edge/corner snapping, paired split resize, and 8-way border resize
- Native minimize, shared floating/maximized stacking, and modal parent handling (`lerp_native` pkg-config flag for [`hyprdecor`](https://github.com/thelerp/hyprdecor))
- Mission Control workspace/window overview
- `xdg-session-management` persistence and dead-locker recovery (`misc.allow_session_lock_restore`)
- Additional bug fixes and performance improvements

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

Tests:

```sh
cmake -B build-lerp-test -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build-lerp-test --target hyprland_tests
ctest --test-dir build-lerp-test --output-on-failure
```

## Related repos

- [`lerp`](https://github.com/thelerp/lerp): Hyprland Lua config, themes, CLI helpers, installer, docs
- [`core`](https://github.com/thelerp/core): `LerpCore` QML services and C++ `SettingsCore` modules
- [`mac`](https://github.com/thelerp/mac): Quickshell desktop shell, Settings app, `LerpLock`, `LerpGreeter`
- [`greeter`](https://github.com/thelerp/greeter): `greetd` Wayland greeter backend
- [`hyprdecor`](https://github.com/thelerp/hyprdecor): C++ window decoration plugin

## License

Based on [Hyprland](https://github.com/hyprwm/Hyprland) by Vaxry and contributors. `BSD-3-Clause`, see [`LICENSE`](LICENSE).
