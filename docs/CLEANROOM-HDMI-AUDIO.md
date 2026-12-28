# HDMI audio driver: clean-room provenance

`drivers/bcm2712/hdmi_audio_hw.cpp`, `drivers/bcm2712/hdmi_audio_engine.cpp` and `drivers/bcm2712/hdmi_audio_calc.hpp` (plus the
internal header they share) drive BCM2712 HDMI audio: the MAI audio formatter, Audio Clock Regeneration, the
Audio InfoFrame in packet RAM, a cyclic DMA40 channel feeding IEC 60958 subframes, and an IOAudioFamily device
and engine for CoreAudio. All of them are original MIT code written under a clean-room process.
`drivers/bcm2712/hdmi_audio_bcm2712.hpp` is the interface the display driver and the boot entry point call.

The driver is opt-in: boot with `malum_hdmi_audio=1`. `malum_hdmi_audio_thr=<value>` overrides the MAI FIFO
threshold register for tuning.

## Why
- The previous HDMI audio driver (ported from Pectin in December 2026) was found to follow the Linux `vc4_hdmi`
  and `bcm2835-dma` drivers, which are GPL-2.0, more closely than Malum (MIT) allows.
- It was removed from `main` on 2026-12-18 and this rewrite replaces it.

## Process
1. **Specification.** One party (the specification writer) read the removed driver and the Linux sources and
   wrote a functional specification in prose and tables, with no code: register map, required hardware state,
   formulas, the InfoFrame and DMA contracts, the IOAudioFamily integration, error handling and test vectors.
   Tuning values from the old drivers (FIFO thresholds, poll and stall periods, the playback sample offset) were
   left out on purpose and replaced by the constraints a correct value has to meet, so the implementer chose
   them independently.
2. **Implementation.** A separate implementer wrote the new code in an isolated workspace with no access to the
   removed driver, the Linux sources, the Malum repository or the network. Its only inputs were:
   - the specification;
   - the interface header;
   - Malum's own helper headers (`vma2_kpi.hpp` with its generated slot table, `malum_platform.hpp`,
     `board_info.hpp`, `firmware_fdt.hpp`).

   Feedback to the implementer was limited to compiler errors, test results and references to sections of the
   specification.
3. **Verification.**
   - The implementation was checked for copying against a list of identifiers, comment and log phrases and
     code-shape fingerprints taken from the removed driver and the Linux sources, and for identifiers that occur
     only in those sources.
   - Function was checked with host tests built from the specification's test vectors
     (`tests/hdmi_audio_calc_test.cpp`) and the kext build with its exact flags.
4. **Integration.** The implementer's files were copied in unchanged apart from formatting with the
   repository's clang-format style. The host test was renamed to `tests/hdmi_audio_calc_test.cpp`.
5. **Hardware feedback.** The first Pi 5 boot panicked inside `IOAudioDevice::activateAudioEngine`: the engine
   reached `IOService::attach` before `IOAudioEngine::init` had created its registry table. The fix went through
   the same loop. The specification writer added the init requirement and the disposal rules to the
   specification as ABI facts taken from the kernelcache, and the implementer got the panic log plus section
   numbers and made the fix (round 5). `tests/test_hdmi_audio_lifecycle.py` checks the ordering in the source.
   The next boot registered the device, but the first playback stalled: the MAI registers were addressed from
   the HD block base instead of the port's MAI window, and the LPCM format code sat in the wrong field. The
   implementer got the serial log plus section numbers and fixed both (round 6). New host tests check every MAI
   register address against the port window and the format word for every rate.
   With playback running, Core Audio kept re-anchoring and reported loop timestamps that did not increase.
   The loop count was also about three times too high. The cause was the loop tracking rule, which counted
   any backward step of the polled DMA position as a ring wrap. The specification writer replaced it with
   forward-distance wrap detection and strictly increasing loop timestamps, and added a periodic rate
   diagnostic. Following the owner's request, the same revisions specified a software volume and mute control
   (177 steps, 0 to -66.2 dB) and the Malum names (`malum::hdmi_audio`, `[MALUM-AUDIO]`,
   `MalumHdmiAudioDevice` / `MalumHdmiAudioEngine`). The implementer made both changes (round 7), and the
   host tests cover the wrap, timestamp and gain rules.
   On the next boot the engine stopped 0.4 s after starting, and nothing was audible. The DMA source pointer
   and remaining length still agreed with each other, while the MAI FIFO read full and overflowed and the
   DMA request stayed asserted. From that evidence the specification writer established that the MAI FIFO
   holds 32 entries, so the implementer's default refill threshold of 48 could never be reached and the
   transfer ran unpaced. The revised specification bounds the thresholds by the FIFO size and applies the
   device tree's burst flag. It also separates a stalled DMA from a moving DMA whose position cannot be
   trusted, measures the transfer rate over a 750 us window, and adds a one-shot start diagnostic that
   logs the raw DMA and MAI registers. The implementer chose new thresholds and made the changes (round 8).
6. **Review before the next hardware test (round 9).** A different implementer reviewed the driver inside
   the repository. Read for it: the specification, the implementer's own files and notes, the round log and
   Malum's own sources. Not read: the removed driver, any Linux source, the specification writer's working
   files. The changes, none tried on a Pi yet:
   - The stream survives losing the link. Up to round 8 an unplug, a mode change or a transport fault stopped
     the engine and the playing app got an error. The loop tracking now carries on from a software clock and
     the DMA joins again at the current frame. This went beyond the specification of the time;
     revision 8 adopts it.
   - A failed start undoes everything it did, and an MAI that was left enabled because its link had gone is
     reset by the next start. Before, that start and all later ones were refused.
   - Every DMA CS write carries PROT, port registers are left alone while the display driver has the link
     down, loop timestamps are taken next to the position read, and the DMA stops before halt and restart.
   - Both HDMI ports, monitors swapped at run time and a first monitor connected after boot are handled.
   - ACR N is searched within the HDMI limits for clocks where the recommended N is more than 0.2 ppm off.
   - Volume and mute ramp over 256 frames, and counters are published in the IORegistry.
7. **Changes after the round 9 copy check (round 10).** The verifier sent a list of required changes, and the
   specification writer issued revision 8, which adopts the software clock and answers round 9's questions.
   The implementer read those two documents and nothing else from that side. Not tried on a Pi yet:
   - ACR N is always a multiple of 128, checked against the specification's table of N/CTS pairs.
   - Teardown resets the MAI and stops ACR before the boot InfoFrame goes back into its packet slot.
   - A start attempt, undo included, has one deadline and ends within 250 ms; its duration is published.
   - An MAI left running by a lost link must be seen to stop after its reset, or the start is refused.
   - The diagnostic snapshot reads the MAI only while the link is up.
   - Log messages that earlier revisions had worded are now the implementer's own.
   - The hardware state moved to the heap, which frees 344 bytes of the kext's writable data.
8. **First run of that code on a Pi (round 11).** Playback ran on the clock with no transport fault, but two of the
   first 365 writes came after the DMA had passed them. From the test's counters alone the implementer:
   - anchored loop 0 at the moment the DMA starts. It had been taken after a log line, about 11 ms late.
   - added counters for when writes are late and by how much, and a histogram of their lead.
   - added `malum_hdmi_audio_offset` to try other distances between CoreAudio and the DMA.
9. **Sound quality and formats (round 12).** The owner heard round 11 play on a TV. From revision 8 and the macOS SDK
   headers the implementer:
   - applies the volume to the full-precision mix and rounds once. Samples that are whole 16-bit steps pass
     unchanged at full volume; anything else gets triangular dither. Before, the mix was cut to 16 bit first.
   - offers every rate the monitor's EDID lists for stereo 16 bit. The table is ready for more formats, but 20 and
     24 bit and more than two channels stay off until the specification covers them.
   - starts a device that macOS does not know yet at -9 dB instead of full volume.
   - publishes a checksum of the samples sent and the port's registers, and added
     `malum_hdmi_audio_test_sad` to test formats that the monitor does not take.

   Four of these differ from revision 8 on purpose: the starting volume, volume before the clamp, rounding to the
   nearest step, and the dither.
10. **More formats (round 13).** From the addendum of revision 9 the implementer added 20 and 24 bit, 5.1 and 7.1.
    Not tried with a receiver yet. The addendum marks what no source settles, and that stays off:
    - 20 and 24 bit, and 7.1 at 176.4 and 192 kHz, need `malum_hdmi_audio_unproven`.
    - A descriptor for 8 channels does not count for 2 or 6. Odd channel counts and layouts with gaps do not exist.
    - A rate that the blanking of the current video mode has no room for is neither offered nor accepted.

    After the copy check of round 12, the checksum behind `malum-audio-probe exact` covers what is read back from the
    DMA buffer. The one-shot start diagnostic of round 8 is gone, which departs from the specification; the published
    counters carry the figures needed since round 10.

11. **Formats follow the video mode (round 14).** The verifier found that the offered rates were worked out once per boot.
    A mode with less room left the stream silent, and one with more room showed nothing new. Now the list is made again
    half a second after a mode change or a change of monitor. If the format in use is no longer in it, the stream pauses
    and goes on with the same channels and bits at the preferred rate: 48 kHz, or if that is not offered 44.1, 32, 96,
    88.2, 176.4 or 192 kHz, in this order. If no rate is left for them, it takes the first offered format of the table,
    which starts with 16-bit stereo. It does not go back by itself. An engine that does not pause is asked again a few
    times, and the list is updated at the latest when playback stops. The number of channels is limited to what the
    first monitor lists. Not tried on a Pi yet.

## Living with the null output device

With `malum_hdmi_audio=1` and a monitor that takes audio, the kext publishes `MalumHdmiAudioDevice`. The
[null output plug-in](../malum-audio/README.md#null-output-device) watches for it and withdraws its own device,
so HDMI is the only output and macOS makes it the default. The HDMI device stays when the monitor is unplugged
and runs on its software clock until one is back. Without an audio-capable monitor since boot, the null device
is the output.

The full record is kept by the maintainer: specification, isolation configuration, prompts, transcripts,
workspace history, copy-check outputs and hash manifests. It is available on request for licensing review.

## Later mechanical rename

The C++ namespace, log tags and boot-args in these files were changed to the project's
current name (`malum`) by script. No logic changed. The records of the clean room keep the
names that were in use at the time.
