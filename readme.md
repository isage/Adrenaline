<h1 align="center">Adrenaline</h1>


A software that transforms your PS Vita into a two-in-one device.

What is Adrenaline?
-------------------

Adrenaline is a software that modifies the official PSP Emulator using [taiHEN CFW framework](https://github.com/yifanlu/taiHEN)
to make it run a PSP 6.61 custom firmware. Thanks to the power of taiHEN, Adrenaline can
inject custom code into the IPL which allows unsigned code to run at boottime.

Besides that, other things are implemented as part of Adrenaline, like:
- Graphical filters
- Save State
- PSPemu Flash to VITA Memory Card redirection
- PSPemu Memory Card to VITA drive/path redirection
- PSPemu System Storage to VITA drive/path redirection
- Custom Kermit⇄Allegrex commands

What is Epinephrine?
--------------

Epinephine is the PSPemu Custom Firmware that comes with Adrenaline by default.
It is a modernization of TN-CEF that is descendent of the TN-V CFW for PSP.

It is the CFW the launches the XMB, do system module patches, provide CFW API for homebrew software, and more.

Epinephrine is designed to restore a more complete PSP firmware environment on PSPemu, including access to the XMB, system modules, plugins, and CFW features. It supports PSP games, updates, DLC, compressed ISO formats, and custom homebrew, as well as additional compatibility patches for PS1 games.

What is Pentazemin?
--------------

Pentazemin is a special eCFW module of Epinephrine that is responsible to do necessary integrations with Adrenaline and patches in system modules to make them work as expected on the particularities of this environment.

Although this is developed alongside Epinephrine, the module itself is CFW agnostic, for that reason, other eCFW can load it to receive the integrations with Adrenaline "for free", ARK-5 does this. Than means that all new developments and improvements in this module goes to all eCFW modules that use it.

----

Documentation
-------------

The detailed documentation can be found in the [Adrenaline Manual Site](https://adrenaline.sarcasticat.com/docs/).

How to update
-------------
If you have already been using Adrenaline, simply open Adrenaline.vpk as zip file and copy all modules from sce_module to `ux0:app/PSPEMUCFW/sce_module`. **reboot afterwards**

Alternatively, you can download [this file](http://adrenaline.sarcasticat.com/EBOOT.PBP) and use [VitaShell](https://github.com/RealYoti/VitaShell/releases) to copy it to the `ux0:/pspemu/PSP/GAME/UPDATE/` directory. Afterwards, launch Adrenaline and run the update application.

If you already installed 7.1.0 or later, you can also use the 'System Update' button from the XMB to download the update with the console itself.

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

Changelog
---------

Full changelog at the [documentation changelog page](https://adrenaline.sarcasticat.com/docs/XX-Changelog.html).

# Building

## Dependencies
- [pspsdk](https://pspdev.github.io/) + psp-packer binary in your $PATH
- [vitasdk](https://vitasdk.org/)
- [python3](https://www.python.org/downloads/)
- only to change the shaders of the 960x544 renderer: [Vita3K-Shacc](https://github.com/shoui520/Vita3K-Shacc) or `psp2cgc`

## Building
- `cmake -S cef -B cef/build -DCMAKE_BUILD_TYPE=Release`
- `cmake --build cef/build`
- `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCEF_CMAKE=1`
  - the precompiled shaders in git are used by default
  - to compile them and update the file in git, add `-DGE_COMPILE_SHADERS=ON`
  - out of date precompiled shaders are an error, add `-DGE_STALE_SHADERS_ERROR=OFF` to only warn
  - with Vita3K-Shacc, also add `-DGE_SHADER_COMPILER=/path/to/vita3k-shacc -DGE_SHACC_CONFIG=/path/to/shacc.conf`
- `cmake --build build`
- grab VKP from `build/bubble/`

## Building updater
- Build adrenaline (sse above)
- (optionally) modify `cef/updater/psp-updatelist.template`
- `cmake --build build --target updater`
- resulting files are `EBOOT.PBP` and `psp-updatelist.txt` at `build/updater`
