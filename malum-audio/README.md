# malum-audio

User-space audio pieces for Malum.

## Null output device

HDMI audio is opt-in for now, and not every monitor takes sound. With no output device at all, some apps
won't play anything: Safari shows a video error instead of starting the video. [`null/`](null/) is a CoreAudio HAL plug-in,
`MalumNullAudio.driver`, that publishes one output device so those apps have somewhere to send audio:

- **Malum Null Audio**, UID `org.projectmalum.audio.null:output`, transport "Virtual".
- Stereo, 32-bit float, 44.1 or 48 kHz (48 kHz by default).
- Its clock runs off `mach_absolute_time()`, so playback takes as long as it would on real speakers. The
  samples are thrown away.
- It can be the default output and system output device. If it's the only output device, macOS picks it.
- Volume and mute controls, so the volume keys and menu work. They don't change anything you can hear.
- It withdraws once the kernel publishes the [HDMI audio device](../docs/CLEANROOM-HDMI-AUDIO.md), so HDMI
  becomes the default output on its own and Sound settings has no dead entry.

It's written from the public `AudioServerPlugIn.h` API only. [null/CLEANROOM.md](null/CLEANROOM.md) lists
what was read.

### Building

On an Apple silicon Mac with the Xcode command line tools, from the repo root:

```bash
bash malum-audio/null/build.sh
```

That builds `build/malum-audio/MalumNullAudio.driver` (arm64, Cortex-A76 baseline, ad-hoc signed over the
whole bundle), `build/malum-audio/malum-null-audio-probe` and `build/malum-audio/malum-audio-probe`, checks
that the plug-in withdraws when it should, and prints the CDHashes. Set `MALUM_OUT_DIR`
to build somewhere else.

### Installing on the Pi

1. AMFI still runs on Malum, so the plug-in's CDHash has to be in the boot trust cache. Append
   `build/malum-audio/MalumNullAudio.driver/Contents/MacOS/MalumNullAudio` (and
   `build/malum-audio/malum-null-audio-probe` if you want to run the probe) to the comma-separated
   `--extra-bins` list, the same way as for the
   [Metal plug-in](../drivers/v3d71/metal/README.md#pairing-it-with-the-image), and repack. Check that the printed
   CDHashes show up in the packer output. Repack whenever you rebuild or re-sign the plug-in.
2. Copy the whole bundle to the Data volume, owned by root and not writable by anyone else, like the
   system's own plug-ins:

   ```bash
   sudo mkdir -p /Library/Audio/Plug-Ins/HAL
   sudo cp -R MalumNullAudio.driver /Library/Audio/Plug-Ins/HAL/
   sudo chown -R root:wheel /Library/Audio/Plug-Ins/HAL/MalumNullAudio.driver
   sudo chmod -R u=rwX,go=rX /Library/Audio/Plug-Ins/HAL/MalumNullAudio.driver
   sudo killall coreaudiod
   ```

   launchd restarts coreaudiod on its own, and coreaudiod loads the plug-in in its
   `Core Audio Driver (MalumNullAudio.driver)` helper process.
3. Check it:

   ```bash
   system_profiler SPAudioDataType | grep -A6 "Malum Null Audio"
   ./malum-null-audio-probe            # device, format and the current default output
   ./malum-null-audio-probe clock 5    # PASS if the device clock and the IOProc both run at the nominal rate
   afplay /System/Library/Sounds/Ping.aiff
   ```

   If another output device is the default, run
   `./malum-null-audio-probe set-default org.projectmalum.audio.null:output`.

To remove it, delete `/Library/Audio/Plug-Ins/HAL/MalumNullAudio.driver` and run `sudo killall coreaudiod`.

### How it works

[MalumNullAudio.c](null/MalumNullAudio.c) is a single CFPlugIn. `Info.plist` maps the
`kAudioServerPlugInTypeUUID` type to the `MalumNullAudio_Create` factory, which returns a static driver
interface. The objects are fixed: plug-in (1), device (2), output stream (3), volume (4) and mute (5).

- Each object has one function that answers all its properties, used for `HasProperty`, the size query and
  the data query alike.
- `StartIO` from the first client stores the host time as sample 0 and bumps the clock seed.
  `GetZeroTimeStamp` returns the latest whole 16384-frame period before now, computed from that anchor, with
  no locks.
- Only the `WriteMix` IO operation is taken, and it does nothing with the buffer.
- Changing the sample rate goes through `RequestDeviceConfigurationChange`, so the host stops IO first.

## Audio probe

[`malum-audio-probe`](probe/audio_probe.c) checks any CoreAudio output device, HDMI included. It uses the
default output unless you give it a UID:

```bash
./malum-audio-probe list          # output devices, their rates and controls, the default
./malum-audio-probe clock 20      # sample position against the host clock, gaps and overloads (plays silence)
./malum-audio-probe controls      # volume and mute round trips; puts both back
./malum-audio-probe volume        # volume and mute; `setvolume 0.4 0` sets them
./malum-audio-probe formats       # every format offered and the speaker layout; `setrate 44100` changes the rate,
                                  # `setformat 48000 6 16` rate, channels and bits
./malum-audio-probe exact         # HDMI: is every sample in the DMA buffer the one played? (inaudible)
./malum-audio-probe tone -30      # left, right, both, then every further channel, 2 s each at -30 dBFS
./malum-audio-probe modes         # display modes; `mode <WxH@Hz>` switches, to test sound across a mode change
ioreg -r -c MalumHdmiAudioEngine -l | grep MalumAudio   # the HDMI driver's own counters
```
