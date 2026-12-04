Adrenaline
================================================================================

PSP 6.61 custom firmware for PS Vita - a software that transforms your PS Vita into a two-in-one device

<p align="center">
      <img src="https://github.com/user-attachments/assets/1cfa7cc3-5085-4b66-962c-6185cf0a5b61" alt="Project Logo" width="726">
</p>

What is Adrenaline?
-------------------
Adrenaline is a software that modifies the official PSP Emulator using [taiHEN CFW framework](https://github.com/yifanlu/taiHEN)
to make it run a PSP 6.61 custom firmware. Thanks to the power of taiHEN, Adrenaline can
inject custom code into the IPL which allows unsigned code to run at boottime.

Adrenaline provides the PSP XMB and runs PSP games, homebrew and PS1 titles (including custom
conversions), with save states, graphical filters and other Vita-side integrations.

Requirements
------------
- A PS Vita or PS TV on firmware **3.60 to 3.74**
- [taiHEN](https://github.com/yifanlu/taiHEN)-based CFW (HENkaku/Enso) installed

How to update
-------------
If you have already been using Adrenaline, simply open Adrenaline.vpk as zip file and copy all modules from sce_module to `ux0:app/PSPEMUCFW/sce_module`. **reboot afterwards**

Alternatively, you can download [this file](http://adrenaline.sarcasticat.com/EBOOT.PBP) and use [VitaShell](https://github.com/RealYoti/VitaShell/releases) to copy it to the `ux0:/pspemu/PSP/GAME/UPDATE/` directory. Afterwards, launch Adrenaline and run the update application.

If you already installed 7.1.0 or later, you can also use the 'System Update' button from the XMB to download the update with the console itself.

> [!IMPORTANT]
> **Updating from a version older than 8.0.0:** the plugin configuration format changed in 8.0.0. Plugins are now configured in a single `ux0:/pspemu/seplugins/plugins.txt` file instead of `VSH.TXT`, `GAME.TXT` and `POPS.TXT`. After updating, open the Recovery Menu (hold R while launching Adrenaline) and use **Advanced > Import classic plugins** to migrate the old configuration. See [Plugin Configuration Format](docs/src/04-HomebrewSupport/02-PluginConfigFormat.md) for details.

How to install
--------------
Please only do this approach for a fresh installation, otherwise please refer to the guide above.

1. Remove the Adrenaline bubble and the `ux0:app/PSPEMUCFW/sce_module/adrenaline_kernel.skprx` path from the taiHEN config.txt and finally reboot your device.
2. Download [Adrenaline.vpk](https://github.com/isage/Adrenaline/releases) and install it using [VitaShell](https://github.com/RealYoti/VitaShell/releases).
3. Launch Adrenaline and press ❌ to download the 6.61 firmware. After finishing it will automatically terminate.
4. Relaunch Adrenaline, this time it will go into pspemu mode. Follow the instructions on screen.

Getting rid of double launch bug
--------------------------------
Adrenaline has been redesigned in `6.61 Adrenaline-6`, so you'd need to launch Adrenaline twice every time you reboot your device. To get rid of that, simply write this line to `*KERNEL`

```text
*KERNEL
ux0:app/PSPEMUCFW/sce_module/adrenaline_kernel.skprx
```

Manuals for ISO games
---------------------
Adrenaline now supports displaying manuals for ISO-format games:
1. Obtain/create DOCUMENT.DAT for your game.
2. Rename it to <your_iso_name>.DAT and place next to it.
E.g.: if you have `ux0:/pspemu/ISO/MYGAME.iso` name your manual `ux0:/pspemu/ISO/MYGAME.DAT`

## Changelog

See [CHANGELOG.md](CHANGELOG.md) for the full changelog.

# Documentation

The full manual (installation, Adrenaline Menu, plugins, PS1 playback, CFW settings and developer API)
is available in the [`docs/src`](docs/src/SUMMARY.md) directory.

# Building

## Dependencies
- [pspsdk](https://pspdev.github.io/) + psp-packer binary in your $PATH
- [vitasdk](https://vitasdk.org/)
- [python3](https://www.python.org/downloads/)

## Building
- `psp-cmake -S cef -B cef/build -DCMAKE_BUILD_TYPE=Release`
- `cmake --build cef/build`
- `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCEF_CMAKE=1`
- `cmake --build build`
- grab VKP from `build/bubble/`

## Building updater
- Build adrenaline (sse above)
- (optionally) modify `cef/updater/psp-updatelist.template`
- `cmake --build build --target updater`
- resulting files are `EBOOT.PBP` and `psp-updatelist.txt` at `build/updater`
