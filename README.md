<h1 align="center">
    <img src="docs/logo.webp" alt="ViceRedline" width="640">
</h1>

Automatic lock-on for armed vehicles in GTA VI: the game's own reticle locks the vehicle you are looking at.

**Compatible with ViceHook (ScriptHook VI)** on PC ports of GTA VI running build 1.0.2.1 (the Xbox build, PE timestamp
1794606036). On any other build the mod does nothing.

Works in the P-996 LAZER, the APC and the Ridgway. In the APC the lock works from the turret.

![The Lazer locking a truck](screenshots/lazer-lock-truck.png)
![The APC turret locking a helicopter](screenshots/apc-lock-helicopter.png)

## Support

ViceRedline is free. If you'd like to support its development, you can donate on Ko-fi:

[![Support me on Ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/phkisnice)

## Requirements

- A PC port of GTA VI 1.0.2.1.
- **ViceHook** (ScriptHook VI) installed in your port's `mods` folder; ViceRedline is a ViceHook script (`.asi`).

## Install

1. Copy `ViceRedline.asi` into your port's `mods` folder, next to `ViceHook.dll`.
2. Start the game. `ViceHook.log` shows a `[ViceRedline] ready 1.0.3-alpha` line.

There are no keys or settings. To update, close the game and replace the old `ViceRedline.asi` with the new one. To
uninstall, close the game and delete the file.

## Known limits

Alpha. A vehicle whose only occupant is a turret gunner can be skipped.

## Build from source

Run `build.bat` (Visual Studio 2022 or newer, or the Build Tools, with the "Desktop development with C++"
workload). The output is `build\ViceRedline.asi`. The ViceHook SDK is included in `sdk\vicehook`.

## Reporting bugs

Open an issue at [github.com/paulohenriquekavasouza/viceredline/issues](https://github.com/paulohenriquekavasouza/viceredline/issues)
with:

- **What happened and what you expected**, and the steps to reproduce it: the vehicle you were in, the one you tried to
  lock and where it was.
- **The `[ViceRedline]` lines from `ViceHook.log`**, from the start of that session, pasted as text in a code block.
- **The versions**: ViceRedline, ViceHook and the port you play on.
- **The other mods** in the `mods` folder. If you can, check whether it still happens with only ViceHook and
  ViceRedline there.
- If the game crashed, the port's log from that session.

Search the open issues first: if yours is there, add your log to it instead of opening a new one.

## Check out my other mods

- [ViceNativeELS](https://github.com/paulohenriquekavasouza/vicenativeels)
- [ViceUnbound](https://github.com/paulohenriquekavasouza/viceunbound)
- [ViceUnbound for PS5](https://github.com/paulohenriquekavasouza/viceunboundps5)

## Credits

- [ViceHook](sdk/vicehook) SDK, MIT, by Ethan Aldrich: `sdk/vicehook` with its license and notice.
- GTA VI NativeDB from [ScriptHook VI](https://github.com/modpapi/scripthook-vi), CC BY 4.0, behind ViceHook's
  `natives.h`: native names and ids.

## License

ViceRedline is released under the [MIT License](LICENSE). The ViceHook SDK in `sdk/vicehook` keeps its own license
and notice.

ViceRedline is a fan-made mod. It is not affiliated with or endorsed by the game's developer or publisher.
