- Provide source for psp-packer
- UMD Video
- ADHOC shenanigans
- Fix pspemu resampler on vita side (drop mic patches)
- Apply custom color on initial setup

- Show correct free size on `ef0:` in the XMB
- Find a way to complete POPS title boot from `ef0:`
- Add a working `ef0:` savedata item on XMB
- Context menu not showing for `ef0:` items

- Add in docs that iso drivers support correctly swap disc files.
- Add to docs that Inferno supports substituting UMD drive to UMD-ISO mode.
- Develop a way to ISO drivers to discover/detect disc type dynamically.
    - Switch UMDISO mode to always use inferno if not possible
- Test more UMD MOVIES and attempt to fix issues.