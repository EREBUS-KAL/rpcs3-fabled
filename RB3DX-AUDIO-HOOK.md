# RB3DX audio hook: scope (2026-12-17)

**The question.** Can Rock Band 3 Deluxe play a song straight from its stem files (`.ogg`, `.opus`,
`.mp3`), with no MOGG encoded first? The song layer (see `RB3DX-SONG-LAYER.md`) has to encode every
song folder into one multichannel Vorbis MOGG. Decoding a 3-minute, 7-stem song takes 1.2 s; the
encode takes 15-17 s, and quality settings make no difference (measured 2026-12-17, same note).

**The answer, so far.** Yes, without decoding Vorbis in the emulator. The game already has a
second audio path that reads plain 16-bit PCM WAV. Its WAV reader handles mono and stereo only, but
the stream it feeds takes any number of channels. A stereo WAV may work with no code at all. Full
stems need one small hook on that reader. Nothing below has run in the game yet.

## Method

- The RB3DX EBOOT (`dev_hdd0/game/BLUS30463/USRDIR/EBOOT.BIN`: content id
  `UP8802-BLUS30463_00-ROCKBAND3PATCH05`, SELF revision 0x000a) was decrypted offline to an ELF.
  The decrypter is a standalone script kept in the test environment, outside this repository; it
  does what `rpcs3/Crypto/unself.cpp` does. Every compressed section came out at exactly the size
  its program header gives.
- The code was then read with capstone one function at a time. There was no whole-binary
  disassembly and no game run.
- Addresses below are PPU virtual addresses in that EBOOT. The game's TOC is 0xf06ab0.
- This is the RB3DX EBOOT itself, so it already includes whatever Deluxe changes.

## What the game does

### 1. One function opens every stream file, and `.wav` is its last fallback

`SynthPs3` virtual slot 62 (code 0x87eb88, vtable 0xe45f50) builds three names from a base name.
It tries them in order and keeps the first that opens:

| Name | Stream type |
|---|---|
| `%s.mogg` | `mogg` |
| `%s.mogg.edat` | `mogg` |
| `%s.wav` | `wav` |

- These three format strings sit in one pointer table (0xe71200). That table is used by this one
  function and no other.
- The only other `.mogg` string in the binary (0xd45be8) is used to strip a trailing `.mogg` from a
  name before the stream is opened (0x646c60). So the stream code is handed base names and appends
  the extension itself.

### 2. The stream type picks the reader

`SynthPs3` slot 61 (0x87ed88) compares the type:

- `wav` makes a `WavReader`: 0x44 bytes, constructor 0xa1f720.
- `mogg` makes a `VorbisReaderPPU`: 0xe8 bytes, constructor 0x882d5c.

### 3. `WavReader`: 16-bit little-endian PCM, mono or stereo

- **Format.** Each 16-bit sample is byte-swapped (helper 0xc29660: `(x >> 8) | (x << 8)`), so the
  file is standard little-endian PCM. The constructor reads the channel count and sample rate from
  offsets 2 and 4 of the parsed format, which is where WAVEFORMAT keeps them.
- **Poll (vtable slot 2, 0xa1f13c).** It has exactly two branches:
  - one for 1 channel;
  - one that splits stereo into two buffers, with the 4-byte frame stride hard-coded.

  Each poll reads at most 0x1000 frames.
- **Buffers.** The constructor allocates two 8 KB channel buffers and one 16 KB read buffer.
- **More than two channels would overflow.** A file with 3+ channels makes the reader fetch
  `frames x channels x 2` bytes into that 16 KB buffer. That is a buffer overflow, not a supported
  case.
- **Seek (slot 3, 0xa1f100)** moves to `frame x channels x 2` bytes. So a preview can start in the
  middle of the song.

### 4. Both readers feed the stream through the same two calls

Nothing else in the binary calls these two functions:

| Receiver function | Called by Vorbis reader at | Called by WAV reader at |
|---|---|---|
| `SetFormat(receiver, channels, rate, 0, length)`, 0x853200 | 0x88414c | 0xa1f708 |
| `Deliver(receiver, channel_buffers[], frames, position)`, 0x85140c | 0x884874 | 0xa1f0e4 |

- `Deliver` loops over the stream's own list of channels. It reads one buffer pointer per channel
  from the array it is given. So the stream handles any number of channels; **the two-channel limit
  belongs to `WavReader`, not to the stream.**
- `Deliver` has two paths, chosen by a flag at receiver +0xe9:
  - one copies 16-bit buffers straight through;
  - one converts float buffers to 16-bit.
- Both readers pass the same third argument (0) to `SetFormat`. Which path a WAV stream takes has
  not been traced: **unverified**.

### 5. `VorbisReaderPPU` is not just a PPU decoder

- It checks one import's return value against 0x8041090A. That is `CELL_SPURS_TASK_ERROR_BUSY`
  (`rpcs3/Emu/Cell/Modules/cellSpurs.h:59`). So it exchanges data with a SPURS task. Which import
  it is has not been resolved.
- It also undoes the header obfuscation of encrypted MOGGs (rewriting `HMXA` to `OggS`).
- Its constructor sets up a 60,000-byte (0xea60) buffer. That buffer may be what the 2026-12-16
  crash on 60 KB Ogg pages ran into: **unverified**.

Replacing this reader means taking over a protocol with an SPU task. That is the costly route.

## Options

| | What the layer does | Per-instrument audio (a missed note mutes its part) | Encode | Game code changed | Effort |
|---|---|---|---|---|---|
| **A** | Write a stereo `song.wav`: all stems decoded and mixed. No `.mogg`. Every instrument's track in the DTA lists no channels. | No: the whole mix plays as backing | None (decode and mix, ~1-2 s per song) | None | Hours |
| **B** | Write an N-channel `song.wav` (or serve it as a virtual file) and hook `WavReader` so it splits N channels | Yes | None | Three `WavReader` vtable slots | Days |
| **C** | Replace `VorbisReaderPPU` with a decoder on the host | Yes | None | A reader plus its SPU task protocol | Weeks; not pursued |

### Option A

- **How.** For songs without stems, custom charts already declare instruments with no channels:
  the whole mix is backing. A WAV built that way needs no hook.
- **What it costs.**
  - Missed notes no longer mute their part.
  - Per-stem volumes are lost.
  - The file is 10.6 MB per minute (stereo, 16-bit, 44.1 kHz), against 7.3 MB per minute for the
    MOGGs measured here (22.0 MB for 3.03 minutes).

### Option B

- **How the hook works.**
  - `WavReader`'s vtable (0xe4b260) lies in the EBOOT's writable data segment (PT_LOAD 2, from
    0xdd0000, flags 0x600006, so `PF_R|PF_W`). So the hook is a data write, not a code patch.
  - The write points the Poll, Seek and SetFormat-caller slots (2, 3, 7) at functions that the fork
    registers with `ppu_register_function_at`. RPCS3 places its own HLE functions the same way
    (`rpcs3/Emu/Cell/PPUModule.cpp:381-389`).
- **What the hooked reader does.**
  - It splits N channels into N guest buffers, which it allocates itself.
  - It then calls the game's own `Deliver` (0x85140c) with them, as a guest callback.
- **What is unchanged.** Mixing, panning, muting a part on a missed note, and the per-channel
  volumes from the DTA all stay in the game's code.
- **The WAV file itself.**
  - It can be built by decoding the stems: 1.2 s for the 7-stem test song, measured, against 15-17
    s to encode.
  - Better, the layer serves it as a virtual file and decodes as the game reads, so nothing is
    written to disk. The unmerged `ogg-as-mogg-shim` branch already wraps a file in `sys_fs` this
    way.
  - Written to disk, a 12-channel, 3-minute song would be 190 MB, against 22 MB as a MOGG.
- **Possible side effect.** It would also take the song's Vorbis decode off the SPUs. Whether that
  helps the in-song frame dips is **not measured**.

## Cheapest first experiment

Option A, one song, one game run. The run needs the owner's go-ahead.

- **Song folder.** The layer writes `<name>.wav`: the song's stems mixed to stereo PCM. It writes
  no `<name>.mogg`.
- **DTA.** 2 channels, every instrument track empty, `pans` and `vols` for 2 channels.
- **Passes if:**
  - the preview plays on highlight;
  - the song plays with audio and notes;
  - the log shows `<name>.wav` opened after the failed `.mogg` and `.mogg.edat` opens.

**What a pass settles:**

1. whether retail RB3DX still reaches the `.wav` fallback (no shipped content uses it);
2. whether `WavReader` still works in a retail build;
3. whether `Deliver` takes the WAV reader's 16-bit buffers.

A pass makes Option B a contained build. A failure that is not about the WAV itself (such as a
crash inside `WavReader`) would mean it is dead development code, and B would have to replace the
reader rather than extend it.

## Risks

- **Dead code.** The `.wav` path may be a development leftover that has never run in a retail
  build. The experiment above is what tests this.
- **The sample-format flag.** See section 4.
- **The length field.** The WAV reader passes the sample count as the stream length, where the
  Vorbis reader passes -1. Whether the song's end and the results screen use it is not traced.
- **Read rate.** 12 channels of 16-bit PCM is 1.06 MB/s. That is easy for local disk; a virtual
  file decoding on demand has to keep up with it. Not measured.
- **Scope of the evidence.** Every address and behaviour above comes from reading one EBOOT
  revision. A different RB3DX release moves the addresses. The hook would need to find the vtable
  by its RTTI name (`9WavReader` at 0xd614b8), not by a fixed address.
