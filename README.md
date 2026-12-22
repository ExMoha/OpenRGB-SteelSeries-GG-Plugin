# OpenRGB SteelSeries GG Plugin

Stop SteelSeries GG from overriding your keyboard's RGB colors when using OpenRGB.

If you want to control your **SteelSeries Apex 3** or **Apex 3 TKL** lighting with OpenRGB while keeping **SteelSeries GG** open for features like **Sonar**, GG normally fights OpenRGB and resets your colors back to its own profile.

This plugin fixes that automatically, install it, set your preset in OpenRGB as usual, and your lighting stays put while GG runs in the background.

### Supported Keyboards (verified)
- SteelSeries Apex 3
- SteelSeries Apex 3 TKL

*(Uses OpenRGB's **Direct** mode. Switching to a built-in hardware effect like Rainbow Wave, or closing OpenRGB, automatically hands lighting control back to SteelSeries GG.)*

## Download

Get `OpenRGBGameSensePlugin.dll` from the Releases page. Each release states the
OpenRGB plugin API version it was built for. OpenRGB only loads plugins built for its own API
version, so pick the release that matches your OpenRGB version.

## Install

1. Download the DLL (above) or build it (below).
2. Copy `OpenRGBGameSensePlugin.dll` to `%APPDATA%\OpenRGB\plugins\`.
3. Restart the OpenRGB GUI if it was open before.

Plugins are only loaded by the GUI, not by the background service, so the GUI needs to stay running
in the tray. Make sure OpenRGB is enabled under Windows startup apps (Task Manager → Startup apps).

The plugin does nothing unless SteelSeries GG is installed and
`%PROGRAMDATA%\SteelSeries\SteelSeries Engine 3\coreProps.json` exists. If GG isn't running yet, it
retries registration every 5 seconds and applies the last colors once Engine becomes available.

When the plugin is unloaded, GG takes control of the lighting again.

## Build (Windows)

Requires Qt 6 (MSVC 2022 x64), Visual Studio 2022 Build Tools, and jom.

```
build.cmd
```

The DLL is written to `release\OpenRGBGameSensePlugin.dll`. Set `QTDIR` or `VCVARS` first if Qt or
the Build Tools are installed somewhere other than the default paths.

`OpenRGB/` is a submodule used only for headers. When an OpenRGB release changes
`OPENRGB_PLUGIN_API_VERSION`, update the submodule to that release, update the number in
`GameSensePlugin.json`, fix whatever the API changed, and rebuild.

## Tests

```
tests\run-tests.bat
```

Builds and runs a self-check of the `coreProps.json` address parser against the plugin's real
source. It checks that only `127.0.0.1:<port>` addresses with a valid port are accepted.

## Security

The GameSense port is read from `coreProps.json` in the shared ProgramData folder, which can be
modified by other local users.

Only `127.0.0.1:<port>` addresses are accepted, so the plugin never sends GameSense requests outside
the local machine.

## License

GPL-2.0-or-later. See `LICENSE`.
