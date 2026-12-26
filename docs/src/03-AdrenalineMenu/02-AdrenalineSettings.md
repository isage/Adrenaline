# Adrenaline Application Settings
---

A tab in the [Adrenaline Menu](../04-AdrenalineMenu.md) that allows adjusting various settings related to Adrenaline Application.

<p align="center">
<img src="../assets/03-epi-menu-settings.png" width="70%" />
</p>

## vPSP Custom Firmware

Chooses the PSP Custom Firmware that is going to be loaded by the Adrenaline Application into the vPSP environment.

The available options are:

- **EPI**: Uses the CFW that comes with Adrenaline.
- **ARK**: Uses the [ARK CFW](https://github.com/PSP-Arkfive/ARK-5).

> [!NOTE]
> The `ARK` options is only available if you have ARK savedata files properly installed. Otherwise, only the `EPI` will be available.
>
> Adrenaline searches for ARK savedata files on the selected [`Memory Stick Location`](#memory-stick-location) option first, and falls back to search on `ux0:/pspemu` if not found.

> [!IMPORTANT]
> Changing vPSP Custom Firmware requires to close and reopen the Adrenaline Application to take effect.

## PSP Resolution

Chooses the resolution PSP games are drawn in.

The available options are:

- **480x272**: The PSP's own graphics chip draws the game, as on a real PSP.
- **960x544**: The Vita's GPU draws the game, in the full resolution of the screen.

It only affects PSP games and applications. The XMB and PS1 titles look the same with both.

> [!NOTE]
> `960x544` is experimental: not every game runs at full speed or looks right with it. It can be switched at any time while a game is running, but it is not saved. Every game starts in `480x272`.

## Graphics Filtering

Applies graphical filters in the Vita/PSTV screen while the Adrenaline App is open.

It offers these options:

- **Original**: No filtering is applied; displays the original PSP graphics.
- **Bilinear**: Smooths out pixel edges for a softer look.
- **Sharp Bilinear**: Slightly sharper smoothing than bilinear and with scanline effect.
- **Advanced AA**: Advanced Anti-Aliasing. Reduces jagged edges, making graphics less blocky.
- **LCD3x**: Simulates the look of an LCD screen, with subtle scanline effect.
- **Sharp Bilinear without Scanlines**: Like Sharp Bilinear, but without the scanline effect.
- **Scale2x**: Increases the size by 2x of small bitmaps by guessing the missing pixels without blurring the images, making graphics less blocky.
- **Scale2x Plus**: Improvement of the `Scale2x`, by using pixel interpolation to decide the color of the pixels.
- **Scale3x**: Same as `Scale2x`, but increases the size by 3x instead of 2x.
<!-- TODO: Add Scale2x Plus if we keep it -->

> [!IMPORTANT]
> When the **Original** option is selected, all graphics-related options will not take effect.

> [!TIP]
> You can hide the Adrenaline Menu to better see the effects of this options by holding the **SQUARE** button.

## Smooth Graphics

When enabled, apply a stronger smooth effect filter on top of the filter selected on [Graphical Filtering](#graphics-filtering) configuration.

> [!TIP]
> You can hide the Adrenaline Menu to better see the effects of this options by holding the **SQUARE** button.

## f.lux Filter Color

Configures a color filter option that will be applied on top of the other filters.

The available options are:

- **None**
- **Yellow**
- **Blue**
- **Black**

> [!TIP]
> You can hide the Adrenaline Menu to better see the effects of this options by holding the **SQUARE** button.

## Screen Scale X/Y (PSP)

Allows to adjust the horizontal (X) and vertical (Y) scaling of the PSP screen within Adrenaline on XMB/VSH and PSP games/homebrew/applications. This allows you to change the size and aspect ratio of the application display to better fit your Vita/PSTV screen and/or the users' preferences.

> [!TIP]
> You can hide the Adrenaline Menu to better see the effects of this options by holding the **SQUARE** button.

## Screen Scale X/Y (PS1)

Same as [Screen Scale X/Y (PSP)](#screen-scale-xy-psp), but exclusively on PS1 games/homebrew.

> [!TIP]
> You can hide the Adrenaline Menu to better see the effects of this options by holding the **SQUARE** button.

> [!TIP] GrayJack Personal Preference
> For this config, I like to set it to `1.215` on both X and Y axis. Maximizes the size while maintaining the original game proportions.

## Memory Stick Location

Chooses the drive Adrenaline App shows up for the chosen CFW as the Memory Stick drive (`ms0:`).

The options are:

- `ux0:pspemu`
- `ur0:pspemu`
- `imc0:pspemu`
- `xmc0:pspemu`
- `uma0:pspemu`
- `uma0:`

The `uma0:` option can be used to facilitate PS3<->PSVITA data share (e.g. savedata files) for people that does that frequently.

## System Storage Location

Chooses the drive Adrenaline App shows up for the chosen CFW as the System Storage drive (`ef0:`).

The options are:

- `Disabled`
- `uma0:pspemu`
- `xmc0:pspemu`
- `ux0:pspemu`
- `uma0:`

The Epinephrine CFW has support to show the System Storage drive on the XMB/VSH and able to use it on the XMB with some limitation (currently):

- Unable to boot PS1 titles from `ef0:`
- The XMB is not showing the System Storage free space
- The Saved Data Utility for the system storage doesn't work on the XMB
- The XMB context menu doesn't open in the System Storage items

> [!INFO]
> The System Storage will not show in the XMB/VSH when using ARK, but software is able to see and handle the drive. Launching titles can be done by using the ARK's Custom Launcher.
>
> The same limitations apply to using Adrenaline with ARK, although the most affected for ARK is the boot of  PS1 titles.

## USB device

Selects the device that will show up when connecting the Vita to a system via USB.

The options are:

- **Memory Card**
- **Internal Storage**
- **sd2vita**
- **psvsd**

## Skip Adrenaline Boot Logo

When enabled, it skips the Adrenaline logo at the start of the Adrenaline Application.

