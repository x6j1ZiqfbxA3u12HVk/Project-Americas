# Audio: the console's decoders and DSP in software (2026-12-14)

## What the title does (measured, run 285)

- **Output works already.** The title opens the PC's default playback device itself, through
  COM (`CoCreateInstance` of the MMDevice enumerator, then `ISpatialAudioClient` / `IAudioClient`;
  the GUIDs are in `game_scarlett_master.exe` at 0x65f37a0-0x65f39d8), in `aud_spatial_init_q`
  (+0x1e7f580, hooked: `audio: the title's output:` names the device, and for a failed setup the
  COM step that fails; ref\larp's notes: a failed setup leaves the title without sound).
  Run audio-output: set up on the SSL 2 MKII's Output 1/2, stereo mix, 44.1 kHz.
  - Windows' per-session peak meter does not see `ISpatialAudioClient` streams: it read 0 for a
    lab program playing a tone through one (`scratchpad\spatialmeter`), while a loopback capture
    of the device from another process found the tone at its level (0.00075 of 0.001 over the
    window); a plain `IAudioClient` stream of the same tone read 0.001 on the meter. So the
    0.0000 the game's session showed in run 285 says nothing; the device's output, captured from
    another process, is the measure (`loopcap`).
- **What it mixes comes from three console units, all silent in our runtime:**
  - `xapu.dll` (Opus): one connection, `DecodeOpus`, 256 streams, 2 queued commands each,
    1,040 KiB, `DisableFifoOrdering`. Process commands write zeros.
  - `AcpHal.dll` (SHAPE): 350 XMA contexts, no other SHAPE units, no flowgraph. Commands seen:
    2 (register messages), 5 (enable an XMA context), 7 (disable one). Enabled contexts never
    decode, so their output rings never fill and the title never reads them (command 18 is not
    seen).
  - `chad.dll` (XDSP): convolution reverb, 128 streams, mono, 24 s of impulse response. Blocks
    come back as zeros.
- ref\larp's notes add, from their runs: music is Opus (their issue "music silent while voices and
  effects play"); phone calls connect `DecodeConvertOpus` and `ConvertPCM` (their "missing voice
  audio on phone calls"); the title uses the XMA contexts without flowgraphs.

## Sources read

- GDK: acp-overview, shape-overview, scarlett-audio, xapu-overview, the single-stream decode
  walkthrough, xdsp-overview, the convolution walkthrough; reference pages `SHAPE_XMA_CONTEXT`,
  `ACP_COMMAND_TYPE`, `XApuProcessType`, `XApuCommandType`, `XApuCommandOptions`,
  `XApuConnectOptions`, `XApuStateOptions`, `XApuDecodeConvertActivateCommand`,
  `XApuDecodeConvertCommand`, `XApuResult`, `XApuConnectInputParameters`, the XAPU errors.
- ref\larp: `larp-hle\src\modules\audio.rs` (ACP, XMA voices), `apu.rs` (XAPU), `dsp.rs` (XDSP),
  `larp-formats\src\xma.rs` (their XMA2 decoder, after FFmpeg's). ref\vodka: the same modules, with
  libopus 1.5.2 in place of a Rust Opus decoder.
- Research: FFmpeg's `libavcodec\wmaprodec.c`, `wmaprodata.h`, `xma_parser.c`
  (`C:\Project Americas\tools\downloads\ffmpeg-src`, read only).

## Design

### 1. XAPU: Opus and the high-quality rate converter (`hle\audio_streams.cpp`)

- Opus through libopus 1.5.2 (the codec's reference implementation; RFC 6716 is its source),
  fetched by CMake at a pinned SHA-256 and linked statically. No encoder at run time.
- Every command is done when it is queued, as now: results are ready at once, in command order.
- `DecodeOpus`: one packet decoded into float PCM; `firstFrameIndex` and `frameCount` cut the
  decoded frames; interleaved or deinterleaved output (left at 0, right at `outputFrameCount`).
- `DecodeConvertOpus` and `ConvertPCM`: the decoded (or given) frames go into the stream's
  converter, which gives out whole outputs of `maxFrameCountPerOutput` frames (all it has with
  `Flush`). Deinterleaved output puts the right channel at `maxFrameCountPerOutput`.
  `stateData` holds the four counts the result page names.
- The converter is ours: a band-limited (windowed-sinc) interpolator with a cutoff that follows
  the pitch, so a pitch above 1 does not alias. The pitch moves toward each command's target by
  its ramp rate per output frame. ref\larp interpolates linearly, which aliases and dulls; the
  console's is "high quality" (the GDK page), so ours is too.
- `Reset` resets decoder and converter, or the decoder alone with `XApuCommandOptions::Decoder`.

### 2. XMA: our XMA2 decoder and the SHAPE XMA contexts (`src\audio\xma.cpp`, `hle\audio.cpp`)

- The decoder: XMA2 is WMA Pro restricted to at most two channels, 512-sample frames and
  subframes of 512, 256 or 128 samples, packed in 2,048-byte packets. Written from FFmpeg's
  decoder (research), our own code; its tables are the format's (Huffman codes, run/level
  tables, band edges), converted from `wmaprodata.h`.
- Contexts are decoded on one thread of ours. An enabled context's input buffers (2 KiB
  packets, `validBuffer`, `currentBuffer`, `offsetRead` in bits) are walked frame by frame; the
  samples (16-bit, channels interleaved) go to its output ring of 256-byte blocks at
  `offsetWrite`, while `validWrite` is set, up to the title's read block
  (`writeBufferOffsetRead`, which the title moves itself or with command 18). Loops
  (`numLoops`, `loopStartOffset`, `loopEndOffset`, `loopSubframeEnd`, `loopSubframeSkip`) and the
  start skip (`numSubframesToSkip`) as the context page describes them. When the input runs out:
  `errorStatus` 4 and `errorSet`.
- The overlap buffer (`ptrOverlapAdd`) is how a voice's next context goes on from this one: the
  decoder's overlap state (half a frame per channel and the last block's length, larger than
  the 256 or 512 bytes the title gives the hardware) is kept by us under the buffer's address
  when the input runs out, and taken by the next context enabled with that buffer. ref\larp
  writes a marker into the buffer instead, in case the title copies the buffer's bytes rather
  than passing its address; the `audio:` line counts carries kept and gone on from, which tells
  which the title does.
- Commands run: 5 and 6 (enable), 7 and 8 (disable; it returns once the decoder is not on the
  context, so the "command completed" message means what the page says), 18 (the title's read
  block moves on, the ring is writable again). The decoder thread works at the hardware's audio
  frame (128 samples at 48 kHz) and at once after those commands.
- A frame may run on from the end of one input buffer into the other (the hardware's error 8
  says it waits for that buffer), so the frame walker reads across both.
- Measured against FFmpeg's decoder on the title's own streams (dumped by
  `AMERICAS_XMA_DUMP=<dir>`), sample by sample.

### 3. XDSP: convolution reverb (`hle\audio_streams.cpp`)

**What the title asks for (runs 285, xma-audio-2).** One connection,
`XDspConnectWithMaximumStreamLimit` (384 KiB, 24 s of impulse response, 128 streams, at most 1
channel): mono streams only. It imports Connect, Disconnect, Activate, Deactivate and
SubmitCommand, not SubmitCommandWithEnvelope.

**The GDK (xdsp-overview, the convolution and enveloping walkthroughs, the IR reduction page,
`XDspActivationParameters`, `XDspCommand`, `XDspStatus`).**
- Convolution blocks are B = 512 or 1024 frames. The response arrives in the frequency domain,
  made by the GDK's transform tool; `impulseResponseLengthInFloats / 2` complex values, B of
  them per response block ("numFilterBlocks = irLengthInComplexes / blockFrameCount").
- A reduction block may end the response: one response block that starts with 0xFFFFACE1 and up
  to 15 (cut-off, block index) pairs of 16-bit values. From each entry's block on, only the
  first cut-off bins of a block are used; blocks below 8 are never cut; an entry counts only if
  its block index is above the one before.
- `beginScale` / `endScale`: output frame i is scaled by begin + i·(end − begin)/B.
- One response per command, in order; `lastProcessedCommandSequence` counts them.

**ref\larp (`dsp.rs`, `dsp\convolution.rs`, `dsp\fft.rs`).** Mono B = 1024 only, else
silence. A 2B-point real transform of the block with B zeros after it, bins 0 to B − 1 (no
Nyquist bin, as in the title's blocks); a ring of past blocks' spectra; Y = Σ_p X(t−p)·H(p); the
output is the inverse transform's second half, scaled by 2/(2B), times the command's ramp. A
response whose last block starts with the reduction signature loses that block; its table is not
applied.

**Measured on the title's responses (run dsp-dump, 19 responses, `AMERICAS_DSP_DUMP`).**
- Five stream shapes, all type 1 (convolution), options 0, 1024 frames, mono; responses of 19
  to 95 blocks (0.41 to 2.03 s), each ending in a reduction table.
- The layout is the overlapping one: block 0's first half is silent (1e-6 of its second half),
  and each block's second half equals the next block's first half (relative difference 5e-4,
  the dropped Nyquist bin). Block p is the transform of h[(p - 1)B, (p + 1)B); im[0] is 0 in
  every block (no packed Nyquist bin). Larp's input form is exact for it.
- The reduction tables cut from block 8 (or later) to 32 bins. The blocks they cut hold 0-4.6 %
  of a response's energy, and where they hold any, 99 % of it lies in the bins kept: the
  cut-off counts bins, as the GDK page has it.
- The level: with the plain inverse transform (1/(2B)) the responses peak at 0.008-0.84, as
  responses stored at full scale do; larp's 2/(2B) would put them at up to 1.68, past it. So the
  convolution is exact, y = x * h, with energies 0.02-7.3 (rms gains 0.13-2.7).

**Ours (`src\audio\convolution.cpp`).** The block with B zeros after it through a 2B-point real
transform (a B-point complex one, split); a ring of the last blocks' spectra; the sum of their
products with the response's blocks, each over the bins the reduction table leaves it (AVX2 and
FMA, the response read in place); the inverse transform's second half, ramped from beginScale
to endScale. The ramp always applies (the page says "if neither ... is 1.0"; read as "unless
both are"). Other stream kinds, stereo streams, and block sizes the hardware refuses give
silence; the title asks for none of them.
- Tests: x * h exactly (to 1e-5 of the peak) for B = 512 and 1024 against direct time-domain
  convolution, with responses made by a plain DFT in the title's layout and inputs with no
  Nyquist content; the reduction table equals those bins zeroed; the ramp follows the
  XDspCommand page's formula.
- In the world (run dsp-reverb): ~2,100 blocks per 5 s (8 streams), output peaks 6,000-7,400
  of 32,767, 160 ms of one thread per 5 s (0.077 ms a block).

### 4. Diagnostics

- One `audio:` line every 5 s while voices play: XMA voices active and blocks written, Opus
  packets decoded and refused, DSP blocks done, and the loudest sample of each.
- The end-to-end check is the device's output, captured from another process (a loopback
  capture), against the device idle; the session meter is blind to spatial streams.

## Order of work

1. XAPU (libopus, the converter), with tests: an Opus round trip through libopus's encoder in
   the test only; the converter against a sine at pitches 0.5, 1, 2 (frequency and level).
2. The XMA decoder and the contexts, with tests on dumped streams against FFmpeg.
3. The DSP.

## Measured

- **Opus (run xma-audio, 2026-12-14):** the title's music decodes in real time from the first
  menus: 250 packets and 240,000 frames per 5 s (48 kHz stereo), peaks 26,000-27,700, 19-21 ms
  of decoding per 5 s.
- **The XMA decoder against FFmpeg's** (`ffmpeg.exe` from the Local tools, the dumped buffer
  wrapped in an XMA2 RIFF), on the title's own streams (three dumped by run xma-audio: mono,
  32 kHz, 183-208 frames each): no bad frames; FFmpeg's samples equal ours 576 samples later
  (FFmpeg drops its first frame and 64 samples more; the hardware does neither, the context's
  start skip does it), 99.97 % identical, the rest one step apart (rounding), rms difference
  0.02 of a 16-bit step against signals of rms 5,800-7,700. Run xma-audio-2 dumped 291 more
  contexts (all mono 32 kHz: the title's XMA voices are mono); 24 of them (the 12 longest, 165 to
  735 frames, and 12 across the rest) gave the same: no bad frames, at most one step apart,
  99.93-99.98 % identical, rms difference 0.01-0.03 against signals of rms 3,000-10,000.
- **In the game (run xma-audio-2):** from the first coprocessor commands (enable, read block
  moved on, disable, all in the first second of the title's audio) the decoder ran up to
  35,694 frames (134,590 blocks) per 5 s, 7,100 frames a second, with no bad frame, peaks to
  28,600, in 682 ms of one thread per 5 s (14 %). No context ran out of input with an overlap
  buffer, so no carry was kept. Opus grew to 23,885 packets per 5 s while the world loaded (the
  title decodes many streams at once then), 1.05 s of decoding per 5 s.
- **The inverse MDCT** equals the textbook transform's negative to 1e-12 (lab check): the sign
  FFmpeg's decoder has, so ours matches it.
- **What reaches the device (run audio-level, a loopback capture of the SSL 2 MKII from another
  process every ~6 s; the device idle before the start):** the intro to 0.30 peak; the menu
  music at peaks 0.036-0.040 (rms 0.012); in the world peaks 0.21-0.24 (rms 0.01-0.045), with
  the reverb's blocks at peaks to 6,700. Structured sound, not noise (spectral flatness
  0.08-0.33). One 4 s window as the world loaded read peak 1.13, rms 0.76, past full scale:
  recorded whole in run 286 (below).
- **The burst: the reverb read freed responses (runs 286-287, 2026-12-14).** Run 286's capture
  (30 s pieces, `logs\audio-burst-286`): about 70 s after the start the output stepped to a
  constant -1.0 on both channels, back to 0 after 4 s, again for 13 s, then for good (minutes,
  through the lab's freeze). A thump at each step, and no game sound under it. The DSP's peaks
  then were 8,283-8,972 (16 bits; before: 0-219).
  - *Cause.* GDK, XDspActivate: "In case of convolution processing, the caller may free the
    impulse response memory after this call returns." Our convolver kept a pointer into the
    title's response and read it every block, so once the title freed and reused that memory,
    the reverb multiplied by whatever lay there.
  - *Fix.* The convolver copies the response's blocks at activation (`convolution_keeps_the_
    response_it_was_activated_with` fails on the old code: the title's buffer filled with NaN
    after activation). The 5 s line now gives the wall clock and counts samples that are not
    finite out of Opus and the DSP (the peak skips them).
  - *Run 287* (to 170,000 requests, 15:11:54-15:14:27, five 30 s pieces): no step, the largest
    half-second mean 0.003, peaks 0.06-0.33. The DSP from 15:13:26 at peaks 0-176; no sample
    not finite.
