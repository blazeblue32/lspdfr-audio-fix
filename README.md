# LSPDFRAudioFix

A small ASI plugin for GTA V Legacy that stops LSPDFR audio failing under Proton 11.

This is an unofficial workaround, not affiliated with the LSPDFR developers. It changes no game or
LSPDFR files.

## The problem

After playing for a while, police dispatch voices stop, or all game audio goes silent.
`RagePluginHook.log` shows:

```text
SlimDX.DirectSound.DirectSoundException: Unknown: n/a (-2004287473)
```

That number is `0x8889000F`. Wine traces show LSPDFR creating a new DirectSound device for every
sound and not releasing it. Proton 11 gives each of those its own audio stream, so a limit in the
Linux audio server is soon reached.

## What the plugin does

It redirects `DirectSoundCreate8`. Each request for the default device gets a small stand-in object,
and all the stand-ins forward to one shared device. Requests for a specific device are not shared.

## Memory cleanup (this branch)

LSPDFR also never frees its sound buffers, so memory use grows by roughly 110 MB per 1,000 sounds.
This branch discards the sample data of each finished sound (`MEM_RESET` on the whole memory pages
inside the buffer). The buffer itself stays valid, and LSPDFR's calls on it go straight to Wine.

- Only buffers with exactly LSPDFR's settings (flags `0x00010180`) on the shared device are touched.
- A sound is cleaned once it has been seen stopped for 30 seconds. Checks run every 5 seconds.
- Duplicated buffers are left alone.
- Playing a cleaned sound again would be mostly silent. LSPDFR is not known to replay sounds, but
  another mod using the same buffer settings and replaying them would be affected.

To change the behaviour, create `LSPDFRAudioFix.ini` next to the `.asi`:

```ini
[LSPDFRAudioFix]
CleanupMemory=1
CleanupDelaySeconds=30
```

`CleanupMemory=0` turns the cleanup off. Settings are read when the game starts.

The log says `Memory cleanup on` at startup, then reports how many finished sounds have been cleaned.

## Requirements

- GTA V Legacy with LSPDFR, running under Proton
- An ASI loader, such as the `dinput8.dll` that comes with Script Hook V

## Build

You need a 64-bit MinGW-w64 GCC. Only the first of these has been tried:

| System | Package |
|---|---|
| Arch, CachyOS | `mingw-w64-gcc` |
| Debian, Ubuntu | `gcc-mingw-w64-x86-64` |
| Fedora | `mingw64-gcc` |
| Windows (MSYS2, MINGW64 shell) | `mingw-w64-x86_64-gcc` |

Then run:

```sh
./build.sh
```

This writes `LSPDFRAudioFix.asi` next to the script.

## Install

1. Copy `LSPDFRAudioFix.asi` into the GTA V folder (the one containing `GTA5.exe`).
2. Start the game. `LSPDFRAudioFix.log` appears in the same folder with an `Installed` line.
3. Once LSPDFR plays sounds, the log adds `Created the shared DirectSound device` and then counts
   requests (the first, then every 25th) and cleaned sounds.

If you added `WINEDLLOVERRIDES="winepulse.drv=d"` to work around the problem, you can remove it.

To uninstall, delete the `.asi`.

## What has been tested

All on GE-Proton11-1.

**The memory cleanup has not yet been tried in game.** Outside the game, with silent audio on both
audio drivers:

- 1,000 finished sounds of 108 KB: process memory went from about 144 MB back to about 40 MB.
- Looping, duplicated and differently configured buffers were left untouched.
- Cleaned buffers still accepted calls and replayed without errors.
- About 1,600 sounds on 8 threads ran while cleanup was active, with no errors or early cleaning.
- 600 sounds through the game's `SlimDX.dll` completed.

The shared-device fix, without the cleanup:

- **In game:** one session of about 16 minutes with LSPDFR 0.4.9 on the default PulseAudio driver.
  At least 175 sounds played, audio kept working, and no `DirectSoundException` was logged.
- **Outside the game:** silent test programs, including one using the game's `SlimDX.dll`, ran 400
  to 600 sounds on both the PulseAudio and ALSA drivers. Without the plugin they failed at about
  62 to 65 sounds (the PulseAudio runs used a lowered server limit).

Not tested: sessions of several hours, other Proton versions with the plugin, and Windows (where
the problem is not known to occur).

## Limitations

- The cleanup leaves a small remainder: about 10 MB per 1,000 sounds in testing.
- It depends on how Wine handles `MEM_RESET`. Check memory use again after a major Proton change.
- Releasing a stand-in object does not destroy the sound buffers created through it. They last until
  their owner releases them.

## Licence

MIT. See [LICENSE](LICENSE).
