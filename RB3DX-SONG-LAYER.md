# Rock Band 3 Deluxe song layer

Goal: point RPCS3 at a folder of YARG / Clone Hero songs (`song.ini` + `notes.mid` + audio stems)
and have Rock Band 3 Deluxe list and play them as if they were an installed PS3 DLC pack. The user
does not convert anything and nothing is copied into `dev_hdd0`.

Status: **prototype; listed in the game, not yet played.** One proof run (2026-12-16, CI build
`a5163cf72`, log and screenshots under "First run in the game" below) showed both layer songs in
the RB3DX music library with their metadata, and the game opened the layer-built MOGG. It then
crashed an SPU thread. The cause found offline is the MOGG's Ogg page size; `aad75b6bd` fixes it and
is not yet run in the game.

Evidence labels used below: **measured** (run or read on this machine, with the source named),
**code** (read in this tree, with the line), **relayed** (read by a research agent in another
project's source, not re-checked here), **unverified** (believed, not checked).

## How Rock Band 3 finds DLC on RPCS3

- **measured** (RPCS3 log of RB3DX booting, 2026-12-16): the game opens
  `/dev_hdd0/game/BLUS30463/USRDIR`, stats every entry in it (`USRDIR/gen`, and any other folder
  present), and later opens `<folder>/songs`, `<folder>/songs_upgrades` and `<folder>/licenses` for
  each one. So any folder inside `USRDIR` that holds `songs/songs.dta` is a DLC pack.
- **measured** (same log, 2026-12-17 reading): the DLC scan calls `cellGameDataCheck(type=3)` for
  `BLUS30463`, `BLES00986`, `BLES01611`, `BLUS30147` (Rock Band 2), `BLUS30050` (Rock Band 1) and
  `BLES00385`, so packs installed under the older games' title folders are looked at too. Those
  title ids are not strings in the RB3DX EBOOT, so the list comes from game data.
- **reported** (main RB3DX session, play session started 18:22 on 2026-12-17, its log): the game
  opens song previews straight from the `BLUS30050` packs, e.g.
  `BLUS30050/USRDIR/RB1DLCPACK05OF10/songs/tornadoofsouls/tornadoofsouls.mogg`. So packs there reach
  the library. Not read here (RPCS3 held the log locked); the total song count is not checked.
- **relayed** (Onyx `RB.hs`, PS3 output): a pack is `USRDIR/<PACK>/songs/songs.dta` plus, per
  song, `songs/<short>/<short>.mogg`, `<short>.mid.edat`, `gen/<short>.milo_ps3` and
  `gen/<short>_keep.png_ps3`. `songs.dta` names **one** audio file per song, a multichannel MOGG
  whose channels are assigned to instruments by the `tracks` list.

The last point is what forces some audio work in every option: YARG songs ship one file per stem,
and the game reads one file per song.

## Options weighed

### 1. RPCS3 VFS layer (recommended, prototyped here)

The emulator builds the pack itself and mounts it inside the game's `USRDIR`.

- At boot (`System.cpp:2633`, after `/dev_hdd1` is mounted) it scans the configured folder,
  writes `songs.dta`, copies each `notes.mid` to `<short>.mid.edat` in a cache folder and mounts that
  folder at `/dev_hdd0/game/<title>/USRDIR/SONGLAYER`.
- It encodes a song's stems into a MOGG in two ways. Background encoders (two by default, below
  normal priority) work through the library in title order from boot. And when the game stats or
  opens a MOGG that is not built yet (`sys_fs.cpp:1176` in `lv2_file::open_raw`, `sys_fs.cpp:2026`
  in `sys_fs_stat`), that song is encoded at once on the calling thread. A MOGG is reused until a
  stem changes.
- **Building ahead, without the game**: `rpcs3 --song-layer-build BLUS30463` runs the same scan,
  builds every MOGG that is missing or stale (`RPCS3_SONG_LAYER_JOBS` at a time, default all
  threads but two, below normal priority) and exits. It opens no window and boots no game, so no
  input handler starts (the pad thread is created by the boot's `init_pad_handler` callback:
  **code**, `main_application.cpp`). Progress goes to `<cache>/songlayer/build.log`, which can be
  read while it runs. The cache must be the one the game will use (same config folder), and the
  song folder must be named with the same path, because each MOGG's recipe records its stems'
  paths.
- The MOGG cache has **no size limit by default**. `RPCS3_SONG_LAYER_CACHE_MB` sets one; then a song
  the game asks for that pushes the cache over it deletes the least recently opened MOGGs, and
  every boot trims the cache to it. (The limit was 4 GB by default until 2026-12-17; a library built
  ahead would have been deleted down to it at the next boot.) Background encoding and building
  ahead stop when the cache drive has less than `RPCS3_SONG_LAYER_FREE_MB` free (4 GB by default).
  **measured** (2026-12-17): 16 built MOGGs are 0.83 of their stems' size (413.9 of 499.9 MB, 0.79 to
  0.93 each), so 1,482 RB2/RB3 DLC folders holding 49.76 GB of Ogg stems need about 41 GB
  (**estimate** from those 16).
- **Changing the song folder deletes the cache of every song not in the new one**, at the next
  boot (`prepare_pack`, "no longer in the song folder"). Two configurations that point one cache at
  two folders undo each other's builds.
- **code**: a mount nested below another mount did not show up in a directory listing
  (`vfs::get` listed the children of the mount that resolved the path, not of the directory asked
  for; `VFS.cpp`, the old "Extract mounted subdirectories (TODO)"). Fixed at `VFS.cpp:257`; without
  it `SONGLAYER` would never appear when the game lists `USRDIR`. `sys_fs_opendir` already appends
  those names as directories (`sys_fs.cpp:1868`).

For: the song folder stays the source of truth; adding a song is dropping a folder in it; nothing
is written into the game install; the cache is bounded. Against: it lives in the fork, so it has to
be carried across upstream merges (five small hunks outside the new file), and highlighting a song
the background encoders have not reached yet still freezes the menu for its encode.

### 2. RB3DX-side (DTA scripts inside the mod)

The mod's own scripts would find and load the songs.

- **unverified**: a research pass over the RB3DX repository found nothing that loads songs from
  outside a pack's `songs.dta` on PS3, nor any script able to list a host folder or read
  `song.ini`.
- Even if a script could do that, the game reads one MOGG per song (above), so the stems still have
  to be mixed into one multichannel file by something outside the game. A script cannot encode
  audio.

Rejected: it cannot remove the conversion step, and it would need upstream changes to a mod the
user does not maintain.

### 3. Host-side watcher (a separate tool that writes a real pack)

A program watches the song folder and writes a converted pack into `dev_hdd0`. A Python version of
this was written for testing (`yarg2rb3.py`, kept outside the repo).

- Works with an unmodified RPCS3, and is the easiest to debug.
- But it is the conversion step the user asked to avoid, run in the background instead of by
  hand. Every song is encoded up front (**measured**: 12.3 s for a 2:12 song as a 12-channel
  libvorbis MOGG, so roughly a tenth of each song's length on this PC) and stored twice
  (**measured**: 16.9 MB for that song, about 128 KB per second of audio). It has to be running
  whenever songs change, and it writes into the game install.

Rejected for v0. It stays useful as a reference implementation and for checking a layer-built pack
byte for byte.

### Comparison

| | VFS layer | RB3DX scripts | Host watcher |
|---|---|---|---|
| User converts nothing | yes | no (audio still needs merging) | yes, if the watcher runs |
| Writes into the game install | no | no | yes |
| Disk | MOGG cache, unlimited by default (about 0.83 of the stems) | n/a | full MOGG copy of the library |
| Works on stock RPCS3 | no (fork) | yes | yes |
| First play of a song | instant once the background encoders reached it, else waits | n/a | instant |

## Licensing: EDAT and RAP

- **Official DLC is untouched.** It is EDAT with an NPD header and a non-free license. RPCS3
  decrypts it with the user's own RAP (`sceNp.cpp:702`, `get_rap_file_path`). The layer reads,
  writes and bypasses none of this; it only adds one more pack folder.
- **Layer songs need no EDAT, RAP or klicensee.** The `<short>.mid.edat` file is the user's
  `notes.mid` byte for byte. **code**: RPCS3 serves an EDATA open of a file without the NPD magic as
  plain data (`sys_fs.cpp:1332`, `:1352`: "check if the file has the NPD header, or else assume its
  not encrypted"), and `npDrmIsAvailable` accepts such a file as unencrypted
  (`sceNp.cpp:730`). Onyx's PS3 export instead wraps the MIDI as a free (license 3) EDAT with a
  klicensee derived from a public string (**relayed**). That is needed on a real PS3, and per the
  code above not on RPCS3. **unverified in the game** until the proof run.
- **MOGG encryption.** Onyx says PS3 RB3 cannot play unencrypted (0x0A) MOGGs and encrypts them as
  version 0x0B (**relayed**). The layer does the same by default: AES-128 counter mode with the
  public 0x0B key Onyx publishes, applied only to audio the layer itself encoded from the user's own
  stems. It decrypts nothing. The counter-mode code here is new, not copied: Onyx is GPL-3.0 and
  RPCS3 is GPL-2.0, so no Onyx code may be pasted in. The key is a 16-byte constant.

## What v0 does

- **Formats**: folders with `song.ini` + `notes.mid` (or `notes.chart`, converted: see "Clone Hero
  charts") + `.ogg` / `.opus` / `.mp3` / `.wav` stems (YARG.Core stem names: `song`, `guitar`, `bass`, `rhythm`, `keys`, `vocals`, `vocals_1/2`,
  `drums`, `drums_1..4`, `crowd`). Scanned recursively, up to 8 levels deep, stopping at the first
  `song.ini`.
- **Clone Hero `.sng` files** (a whole song folder in one file, as Clone Hero's song sites hand them
  out) anywhere in the folder: each is unpacked into `<cache>/songlayer/v2/sng/<hash>/` (`song.ini`
  from its metadata, then its files) and read as a song folder named by the `.sng`'s path. An
  unpacking is redone only when the `.sng`'s size or time changes (its stamp is written last, so a
  cut-short one is redone), is skipped when it would leave less than `RPCS3_SONG_LAYER_FREE_MB`
  free, and goes when its `.sng` leaves the folder. The unpacked copy stays, since the MOGG is
  built from its stems, so a `.sng` costs its own size again in the cache. Layout and masking follow
  the format's published specification (mdsitton/SngFileFormat, MIT), which YARG's reader agrees
  with. **Tested offline**: five library songs packed by a packer written from the spec alone (a
  `.chart` song, MP3 stems, album art, two multitrack songs, a file in a subfolder) all parse, all 35
  files come back byte-identical when unmasked in 65,537-byte pieces, `song.ini` matches, and
  broken copies (cut short, a `../` name, an offset past the end) are refused; restarting the mask
  at each piece fails 26 of 35. **Unverified**: a `.sng` made by another tool (none is at hand; one
  from Clone Hero's site or SngCli would settle it), and the unpack step itself, which uses RPCS3's
  file API and only runs in the emulator.
- **Coverage of this library (measured** with a scan of `E:\GAMES\YARC\Songs`): 301 song folders;
  283 have a `notes.mid` with `BEAT` and `EVENTS` tracks and load; the other 18 are `.chart`-only and
  are converted (all 18 convert offline; none has been played). A `notes.mid` without `BEAT` or
  `EVENTS` (none here; files from other tools can lack them) gets them made rather than being skipped
  (see "Preparing a `notes.mid`"). Stems found: 1,846 `.ogg`, 13 `.mp3`.
- **Downloaded customs (Rock Band packages, `CON` / `LIVE`)** anywhere in the folder, usually named
  `..._rb3con` with no extension. The layer reads the Xbox 360 STFS container itself
  (`song_layer_formats.h`, no emulator dependencies) and adds each song in its `songs.dta`:
  - the DTA entry goes into the layer's `songs.dta` with two fixes: a text `song_id` becomes a
    number (the layer's own songs use numbers; how the PS3 game treats text ids is
    **unverified**), and `rating 4` (Unrated) becomes 2 (**relayed**, Onyx: Unrated is locked on
    PS3). `album_art` is turned off only for a package whose art cannot be converted (see "Album
    art");
  - the MIDI is copied as `<folder>.mid.edat` and the lipsync `.milo_xbox` as `gen/<folder>.milo_ps3`
    at boot (that an Xbox milo works on PS3 is **unverified**);
  - the MOGG is copied out when first needed: 0x0B as it is, 0x0A encrypted as 0x0B with the
    package's own seek map kept. 0x0C and later use other keys and are skipped with a log line.
  - **measured** on this library: 35 packages, all one song each, all single-hash-table STFS. 25
    load (19 with 0x0A MOGGs, 6 with 0x0B); 10 are skipped (0x0C: 4, 0x0D: 6). 15 have text song
    ids, 5 are rated 4, all 35 have album art.
  - **Tested offline**, not in the game: a standalone build of the header extracted all 175 files of
    the 35 packages byte-identical to an independent Python extractor (whose 0x0A/0x0B MOGGs parse
    as Ogg from start to end), and its DTA fixes changed exactly the three values in all 35 entries.
    Negative controls: one altered expected hash is reported as a difference; with the rating fix
    switched off, exactly the 5 unrated songs fail.
- **Audio**: one MOGG per song, built by an external ffmpeg with libvorbis. A mono stem stays mono
  and any other becomes stereo, in Onyx's channel order (drums, bass, guitar, vocals, keys, backing,
  crowd). This matters for drums: the MIDI's `[mix N drumsX]` event tells the game how many drum
  channels there are (drums0 = kit 2; drums1 = kick 1, snare 1, kit 2; drums2 = 1+2+2; drums3 =
  2+2+2; drums4 = kick 1, kit 2). The customs' songs.dta give 2, 5 and 6 channels for drums0, 2 and 3,
  and in 278 library songs the stems' own channel counts match all five layouts, so the first
  version, which made every stem stereo, gave 110 songs (drums1, 2 and 4) a drum channel count their
  MIDI contradicts. Stems named for the layout's split (`drums_1` kick, `drums_2` snare, `drums_3`
  kit, with `drums_4` mixed into the kit) get its channel counts. Drum stems that fit no split, such
  as a whole-kit `drums` beside split ones, are mixed into one stereo kit, and the MIDI's mix events
  are rewritten to drums0 (they were only logged before). A mixed kit is held under -1 dBFS by
  ffmpeg's lookahead limiter (`alimiter`, with `latency=1` so it does not delay the drums; needs
  ffmpeg 5 or newer): the library's two mixed kits (NF - Fear and NF - Home, `.chart` songs with
  `drums` beside `drums_2` to `drums_4`) peak at +2.4 and +5.5 dB summed, and after encoding hold
  1,236 and 12,761 samples over full scale without it and none with it. Over the first minute of
  NF - Fear only the 37,816 limited samples differ from the plain sum at lag 0, and every sample
  differs at a lag of one frame or more, so the limiter adds no delay. A charted drum part with no stems gets as
  many silent channels as its layout asks for. Any other charted part with no
  stem gets one silent channel, because the game freezes when a part owns no channel
  (**relayed**, Onyx). Totals of 3 to 8 channels are padded to 9, because ffmpeg's libvorbis
  wrapper reorders those counts into speaker order and would scramble the instruments
  (**unverified**, recalled, not measured).
  The layer then rewrites ffmpeg's Ogg before wrapping it, so that it matches the customs (see
  "Second offline comparison" below): each page's granule position is set to the exact sample count
  and its checksum rewritten, and the seek map follows the customs' rule.
  RPCS3's bundled ffmpeg cannot do this: its native Vorbis encoder "only supports 2 channels"
  (**measured**), and it has no libvorbis (**measured**: encoders in the shipped `avcodec-61.dll` are
  vorbis, opus, aac, flac, mpeg4, pcm, h264_mf).
- **Lead-in**: a folder song whose first note (any instrument or vocal part) comes less than 2.6 s in
  gets whole seconds of silence first. That is Onyx's rule for its Rock Band builds (**relayed**: its
  source says Magma asks for 2.45 s, "but even 2.571 can cause problems"). Every measured custom
  starts at 2.669 s or later. The MIDI gets a 120 BPM measure of that length in front: every event
  moves, the beats of that measure go into `BEAT`, and the song's own first tempo and signature are
  restated where it now starts. The audio gets the same silence before every channel (`adelay`), and
  the preview start moves too. Three of the 283 library MIDIs need it, all official Rock Band 1 songs
  starting at 2.02-2.58 s, plus 6 of the 18 charts. **Tested offline**: on all 283 MIDIs, at 1 s and
  at 2 s, every note-on and text event lands exactly that much later in seconds (8.36 M events, timed
  by an independent tempo walk in the test). The negative control, expecting 0.1 s more, fails all
  566 cases.
- **Text**: song.ini is decoded as YARG decodes it: UTF-16 after a UTF-16 mark, else UTF-8, and
  Latin-1 when the bytes are not valid UTF-8 (older charts), so `songs.dta`, written as UTF-8, never
  gets invalid bytes and a UTF-16 file is not read as empty. Name, artist and album lose the
  TextMeshPro tags Clone Hero and YARG show (`<color=...>`, `<b>`), stripped by YARG's rule.
  Tested on the 301 library files (also written as UTF-16 both ways), 10 decoding and 13 tag hand
  cases; none in the library is Latin-1 or tagged, so both are **unverified** on a real one.
- **Preview and vocal tuning**: the preview window is song.ini's, as YARG reads it (a `preview`
  pair, else `preview_start_time` / `preview_start_seconds` and `preview_end_time` /
  `preview_end_seconds`; no end, or one not after the start, gives 30 s), moved with the audio's
  delay. `tuning_offset_cents` goes to songs.dta. Tested on 9 hand-worked windows.
- **song.ini `delay`**: read as YARG reads it (YARG.Core, MIT, read for behaviour:
  `SongMetadata.cs` takes `delay` in ms when set and not 0, else `delay_seconds`; `SongEntry.cs`
  plays a note at its chart time plus the delay). Rock Band has no such offset, so the audio moves:
  it gets (lead-in - delay) ms of silence while the notes keep the lead-in, and a positive delay
  raises the lead-in to the whole seconds that cover it, so no audio is cut. A `.chart`'s `Offset`
  is ignored, as YARG's chart reader ignores it (it takes only `Resolution` from `[Song]`). **Tested
  offline**: all 283 MIDIs with 12 delays from -2.5 s to +4.3 s, every first note within 1 ms of
  where YARG plays it against the audio, the smallest such lead-in, delay 0 byte-identical to before;
  delaying the audio by the lead-in alone fails. No song here sets a delay (201 say 0, 100 leave it
  out), so it is **unverified** on a real one.
- **Lipsync**: every custom carries a lipsync milo, and a song folder has none, so the layer writes
  `gen/<short>.milo_ps3` itself: one `CharLipSync` that moves nothing (`make_empty_lipsync_milo`).
  Its layout is taken from the 35 customs' milos, which a parser accounts for to the last byte (93
  lipsync objects): milo version 28, one uncompressed block under the `0xCABEDEAF` magic, an
  `ObjectDir` named `lipsync` whose 391-byte body is identical in all 35, and per object a fixed
  17-byte header, the viseme names, one byte per frame (the number of viseme changes) and a zero
  word. The layer uses their smallest viseme set (4 names, seen 3 times) and 30 frames per second of
  song (theirs: 27.6-29.7, ending at the last sung word). The result matches the one-entry custom
  "Bad Boy" byte for byte through its first 483 bytes, and the same parser accounts for all of it;
  against a three-entry custom the comparison fails, as it should. Whether the game needs a milo at
  all, and whether it accepts this one, is **unverified** (risk 2); `RPCS3_SONG_LAYER_MILO=none`
  leaves it out to test that.
- **songs.dta**: fields follow Onyx's RB3 import: `version 30`, `format 10`, `rating 2` (Unrated is
  locked on PS3, per Onyx), `game_origin ugc_plus`, `song_id` from a hash of the folder path.
  `hopo_threshold` is song.ini's `hopo_frequency` (rescaled to 480ths of a beat), else
  `eighthnote_hopo` or `hopofreq` worked out as YARG does (see "Clone Hero charts"), else 170: the
  official exports here set `hopo_frequency` on 192 songs, 22 of them to something other than 170
  (250, 90, 95 or 92), which the game would otherwise judge natural HOPOs by. Difficulty ranks come from the `diff_*` keys in `song.ini`; the rank tables are
  **unverified** approximations.
- **Preparing a `notes.mid`** (`prepare_notes_mid`, in this order; a file that needs none of it is
  served byte for byte, as 214 of the 283 here are):
  1. **Resolution.** A file at another resolution is rescaled to 480 ticks per beat, which every
     measured custom uses (one library song is 960). Note-offs round up and everything else down,
     so notes keep a length, and nothing passes the event before it. Tested on that song (2,524
     notes, every event within one new tick) and on the 282 480-tick files (doubled and halved back
     identical).
  2. **`BEAT` / `EVENTS`**, only when missing, made as the chart converter makes them (`BEAT` from
     the time signatures; `[crowd_normal]` and `[music_start]` at the first note's measure,
     `[music_end]` at the measure after the last note, ten 10% practice sections, `[end]` at the
     last beat within the audio). Measured by removing the official tracks from the library's MIDIs
     and rebuilding them: `BEAT` is identical on 226 of 282 (the rest are authored at double time,
     which the signatures do not show), and all 283 rebuilt `EVENTS` have their markers in order
     and in range. Official charts put `[music_start]` a median 3 beats *after* their first gem
     (257 of 281), so the game accepts gems before it. A file with no notes is still skipped.
  3. **Star power on note 103**, when song.ini's `multiplier_note` is 103 (Guitar Hero's layout).
     YARG (MIT, read for behaviour) then reads star power from 103 in every part and drops the
     parts' solos; Rock Band reads 103 as a solo and overdrive from 116, so each part's 116 notes go
     and its 103 notes move to 116 (`VENUE` is left alone: 103 there is a look). Tested by turning
     all 283 library MIDIs into that layout: each comes back equal to the ordinary preparation of
     the original apart from its solos, with all 13,046 phrases on 116. None here sets 103, so it
     is **unverified** on a real one.
  4. **5-lane drums** (Guitar Hero's kit: green on note 101 for Expert), when song.ini's
     `five_lane_drums` says so or, without it, a lane-5 note comes before any tom marker in the track
     (YARG's scan: a lane-5 note makes the part 5-lane, a tom marker makes it pro, and the first of
     them decides; the first version here took any lane-5 note).
     Mapped by the table YARG plays 5-lane on a 4-lane kit with (MIT, read for behaviour), which the
     `.chart` path also uses: red stays, yellow is the yellow cymbal, blue the blue tom, orange the
     green cymbal, green the green tom; an orange beside a green goes to the blue cymbal unless a
     blue shares the instant, and then the green is dropped. The file's tom markers go (YARG ignores
     them in 5-lane) and each tom gets one, short of its lane's next note; one marker serves every
     difficulty, so a tom and another difficulty's cymbal on one lane and tick go to the tom
     (counted in the log). Tested by rewriting every library `PART DRUMS` as a 5-lane file would
     hold it: the 172 with a green tom come back note for note (804,527 drum notes, no conflicts,
     other tracks byte-identical), the 111 without are left alone, and 4 hand cases pass. None here
     is 5-lane, so it is **unverified** on a real one.

     A part that is not 5-lane but has lane-5 notes is read as YARG reads pro drums
     (`ResolveProDrumsGreenNotes`): one beside a green becomes a blue tom, one beside a green and a
     blue is dropped, any other is a green tom, each with a tom marker where none covers it (a
     conflict with another difficulty's cymbal is counted). YARG does this once a tom marker covers
     a note; without one it keeps a green cymbal and a green tom on one tick, which Rock Band cannot
     show, so the same rule decides there. No library song has a lane-5 drum note; tested on hand
     cases for both orders and both song.ini values (and the `.chart` equivalents), with a control
     that forces 5-lane and fails 4 of 7.
  5. **Clone Hero's guitar marks**, which Rock Band has not got, read as YARG reads a `notes.mid`
     (MIT, read for behaviour): tap notes (note 104, or a Phase Shift tap sysex phrase on one
     difficulty or all) and open notes (the note below green, 95 / 83 / 71 / 59, in a part with an
     `ENHANCED_OPENS` text event, or every note inside a Phase Shift open sysex phrase). An open note
     becomes green (an open beside other frets is dropped) and a tap a forced HOPO. Every note of such
     a part then holds the HOPO or strum YARG gives it with a force marker of its own, so Rock Band's
     rule never decides: a single note no further than the HOPO threshold after the previous one is a
     natural HOPO unless that one has its fret (an open is a fret of its own, so a green after an open
     is a HOPO; a note after a chord holding its fret is not, YARG's `ChordHopoCancellation`, which it
     sets for every `.mid` and every Rock Band CON); a tap overrides all forcing and a HOPO marker wins
     over a strum one; phrases and markers cover their start up to, not including, their end. The
     marks themselves go. Keys get the open notes and no markers. None of the library's files has
     any of these marks, and all 283 are left byte-identical. Tested on 13 hand cases and by turning
     every official forced-HOPO marker in the library into a tap phrase on its difficulty (270 parts,
     16,409 phrases): every one of 528,134 instants comes back with the HOPO or strum Rock Band read
     before. Whether Rock Band 3 itself applies the chord exception is **unverified** (YARG reads Rock
     Band songs that way); no real Clone Hero `.mid` with these marks has been tried.
  6. **Missing difficulties.** A guitar, bass, keys or drums part with notes on some difficulties
     and not others gets the rest as the chart converter makes them: from the nearest difficulty it
     has (harder first), reduced by the measured rules in "Clone Hero charts" when that one is
     harder, copied when it is easier. Guitar and bass HOPOs are read off the source by the rule in
     step 5 (a force marker over the note, else the HOPO threshold with the chord exception), and
     each note made gets a force marker of its own; drum gems keep their ticks, so the file's tom markers still
     apply. One library song (a RhythmVerse custom) is Expert only on all three of its parts; what
     Rock Band 3 does with such a part is **unverified**, and this makes the question moot. Tested
     by removing Hard, Medium and Easy from every official part that has all four (768 parts in 256
     files): each comes back exactly as the reductions make it from the official Expert, with one
     force marker per guitar or bass note and every other event of the file unchanged; that song
     comes back with four difficulties and its Expert as it was. With Expert removed instead, each
     part's Expert is copied from Hard, and all 339,161 copied notes carry the HOPO or strum Rock Band
     read on Hard (the first version of this step missed the chord exception on 201 of them).
  7. **Drum layout**, when the stems fit no split of the MIDI's (see **Audio** above).
  8. **Venue**, below.
  9. **Lead-in**, below (raised when song.ini's `delay` needs room).

  With nothing removed, the output equals the inline pipeline it replaced on all 283 (with step 6
  added to that pipeline for the one song it changes). All of it at once (a copy of each library
  MIDI at 960 ticks, without `BEAT`, `EVENTS` or `VENUE`, star power on 103, a 1.5 s delay) serves
  all 283 with every playable note of the original, missing difficulties filled, within 3 ms of its
  place plus the lead-in (2,793,410 notes), star power back on 116 and the structure whole.
- **Venue**: a `notes.mid` without a `VENUE` track (all 65 of them here are Rock Band 4 exports)
  gets the three events every measured custom opens with, at `[music_start]`. Magma adds a venue
  to a song without one and Onyx always writes one (**relayed**); whether the game needs it is
  **unverified**. Tested offline: exactly those 65 change, each keeping every original event.
- **Album art**: a song folder's `album.png` / `album.jpg` becomes `gen/<short>_keep.png_ps3`
  (256x256 DXT1 with mipmaps down to 4x4, 43,720 bytes), decoded by RPCS3's `stb_image` and
  encoded by `stb_dxt` (public domain / MIT, in the `stblib` submodule), and rebuilt only when the
  picture is newer (about 20 ms a cover). A package's `png_xbox` becomes the `png_ps3` by swapping
  every 16-bit word after the 32-byte header. The header layout is **measured** on the 35 customs
  (version, bits per pixel, format, mipmap count, width, height, bytes per line), and ours is their
  DXT1 header byte for byte; that the PS3 file shares the header and stores the blocks in DDS byte
  order is **relayed** from Onyx's source, since no `png_ps3` is at hand to measure. **Tested
  offline**: all 35 customs convert, an independent decoder reading the PS3 file little-endian gets
  the Xbox file's pixels, all 301 covers encode at 24.3 dB PSNR worst and 33.8 dB median, and the
  control (PS3 data read big-endian) fails them. A homemade encoder was measured 1.2 dB worse at
  the median first, so stb's is used. Whether the game shows the art is **unverified**.
- **Configuration** (`config.yml`, section `VFS`, or environment variables, which take precedence):

  | Setting | Variable | Meaning |
  |---|---|---|
  | `Song layer folder` | `RPCS3_SONG_LAYER_DIR` | the song folder; empty turns the layer off |
  | `Song layer ffmpeg` | `RPCS3_SONG_LAYER_FFMPEG` | an ffmpeg with libvorbis (default `ffmpeg` on `PATH`) |
  | (none) | `RPCS3_SONG_LAYER_MOGG` | `0b` (default), `0a`, or `both`: list every song twice, the copy with an unencrypted MOGG titled `… [0A]` |
  | (none) | `RPCS3_SONG_LAYER_JOBS` | background encoders, default 2, `0` turns background encoding off; for `--song-layer-build`, the encoders (default: all threads but two) |
  | (none) | `RPCS3_SONG_LAYER_CACHE_MB` | MOGG cache limit in MB; default none |
  | (none) | `RPCS3_SONG_LAYER_FREE_MB` | background encoding and `--song-layer-build` stop when the cache drive has less free, default 4096 |
  | (none) | `RPCS3_SONG_LAYER_MILO` | `none` leaves out the empty lipsync milo written for song folders (default: written) |

  Only Rock Band 3 (`BLUS30463`, `BLES00986`) is affected. The pack and the MOGG cache live in
  `<cache>/songlayer/v2/<title>/SONGLAYER/`. The log channel is `SongLayer`.

## First run in the game (2026-12-16)

One boot of RB3DX on the CI build of `a5163cf72`, with `RPCS3_SONG_LAYER_MOGG=both` and two YARG
songs, so four layer entries. **measured**, all from that run's `RPCS3.log` and screenshots:

- **Boot**: `SongLayer: Mounted 4 song(s) at /dev_hdd0/game/BLUS30463/USRDIR/SONGLAYER (0 folder(s)
  skipped, MOGG 0x0B + 0x0A)`.
- **Scan**: the game listed `USRDIR`, statted `SONGLAYER` (the `VFS.cpp` fix works), opened
  `SONGLAYER/songs`, tried `songs_upgrades` and `licenses` (not found, harmless) and read
  `songs/songs.dta` (5050 bytes). It opened no MOGG while scanning.
- **Library**: "VIEWING ALL 87 SONGS" (83 on the disc plus the 4). "(Don't Fear) The Reaper" and
  "(Don't Fear) The Reaper [0A]" sit under D with artist, album, genre, year, length and the four
  charted instruments; the source line reads "Custom Songs"; the art is the default Rock Band cover.
- **Highlighting the song** made the game's `main_thread` open `<short>.mogg` for the preview. The
  layer encoded it there and then: 7 stems, 14 channels, 43 MB, 36.7 s. The menu was frozen for
  that time.
- **Crash**: 340 ms after the game opened the new MOGG, `CellSpursKernel0` died on `Unknown STOP
  code: 0x0` executing zeroed SPU memory, and RPCS3 showed "The PS3 application has likely crashed".

**Cause, found offline** after the run. Twenty-five downloaded customs in the same library decrypt
and parse with the same code (0x0B and 0x0A), so the header and the cipher are right. The difference
is the page size: ffmpeg's Ogg muxer writes one page per second, 53-58 KB at 14 channels, while every
custom uses 3-12 KB pages (libogg's default flushes near 4 KB). The game decodes on the SPU, whose
local store is 256 KB, so an oversized page is a plausible overflow. **unverified** as the
mechanism; the size difference itself is measured. `aad75b6bd` passes `-page_duration 20000`
(median 2.8 KB, max 8.5 KB over the whole song) and moves the cache to `songlayer/v2/` so old MOGGs
are rebuilt. Since then each built MOGG has a `.recipe` file beside it (inputs, their channel counts,
sizes and times, the length, the MOGG version); a MOGG whose recipe differs is rebuilt, so adding or
removing a stem no longer leaves a MOGG that disagrees with songs.dta.

**Pre-flight check**, to run before any further game run: `mogg_preflight.py <customs folder>
<layer .mogg>...` (kept with the test environment, outside the repo) compares layer MOGGs with the
customs on disk. On the crashed MOGG it reports `page 58365 bytes > 12332` and exits 1; on the
remuxed one, "within the customs range", exit 0; with no customs to compare against it refuses a
verdict (exit 2).

**Second offline comparison** (2026-12-17), of the parts the page-size check did not cover. The
MOGG code now lives in `song_layer_formats.h` and is tested outside the emulator against the same 25
customs, with RPCS3's own `Crypto/aes.cpp`:

- *Granule positions.* In every custom, every page's granule equals the sample count worked out from
  the Vorbis block sizes (45,580 pages), except each song's last page, which marks the end trim.
  ffmpeg's muxer writes approximate values instead: 68 of 744 pages wrong by 64-448 samples in a 5:24
  song. The layer now sets them exactly. On ffmpeg's file the decoded audio is bit-identical before
  and after (PCM md5), every rewritten checksum passes both the layer's table CRC and an independent
  bitwise one, and ffmpeg's decoder reports per-frame sample counts equal to the block-size count on
  all 37,542 frames. On the customs the rewrite changes nothing.
- *Seek map.* The old map gave each 0x8000 step the granule of the page holding it. The customs give
  the first sample a decoder can output when it starts there: that granule plus the overlap of the
  page's last packet with the next one (what libvorbisfile reports after a raw seek), and they stop
  adding steps once less than 0x8000 bytes remain. The old rule matched 141 of their 12,492 entries;
  the new one matches all 12,492, and three of the 25 maps byte for byte (the others end their entry
  count earlier, which differs between the tools that made them). If the game seeks by the map, the
  old one would have put the audio 128-1024 samples (3-23 ms) off after each seek. **unverified** in
  the game.
- *Checks.* Parsing verifies every page checksum. Negative controls: one flipped byte per MOGG makes
  all 25 fail to parse; with the granule rewrite skipped, ffmpeg's files report 68 and 1,177 pages off
  the count.
- Left as is: ffmpeg's own demuxer prints "non monotonically increasing dts" warnings on the layer's
  Ogg and not on the customs', before and after the rewrite alike. Its packet durations disagree with
  its own decoder at 1,910 short-after-long block switches, so the warnings come from ffmpeg's
  timestamp guess, not from the data (**measured** as above; why ffmpeg guesses differently on
  ffmpeg-encoded files is not known).

**Also compared, no change needed** (same day):

- *MIDI.* All 283 `notes.mid` files and the 35 customs' MIDIs parse; neither set has sysex events.
  The only track no custom has is `MV VENUE` (29 songs), and every one of those comes from the
  official Rock Band 2 (25) and LEGO Rock Band (4) exports. Notes the customs never use in a track
  (12-15 in the instrument tracks, for example) are also in the official Rock Band 1 and 2 exports,
  "(Don't Fear) The Reaper" included, so the 35 customs are a narrower sample, not a rule. One file
  is 960 ticks per beat; every custom is 480.
- *songs.dta.* The layer's entries have every key that all 35 customs have, at the top level and
  inside `song`, and no key that none has. Missing are only keys some customs carry (`solo`,
  `song_tonality`, `sub_genre`, `mute_volume`, `crowd_channels`, `tracks_count` and a few others).
- *Channels.* In all 25 customs with 0x0A/0x0B MOGGs, `pans`, `vols` and `cores` have one value per
  MOGG channel and `tracks` stays below the count. The layer's proof-run entry agrees: 14 channels,
  14 of each, `tracks` on 0-11 with 12-13 left as backing.

## Second run in the game (2026-12-17)

The CI build of `c9e64b80a` (run 49908016435), the isolated test setup, 23 song folders from a
download of the official Rock Band 2 DLC as YARG / Clone Hero folders (`song.ini`, `notes.mid`, Ogg
stems, `album.jpg`), `RPCS3_SONG_LAYER_JOBS=0`. **measured**, from that boot's `RPCS3.log`, its
screenshots and Windows' audio meter:

- **Mount**: `Mounted 23 song(s) ... in 532 ms (0 from 0 package(s); 0 folder(s) skipped; MOGG 0x0B)`.
  The first boot of these songs took 39,096 ms, with the disk saturated by an unrelated unpack; a
  later boot took 77 ms.
- **Library**: "VIEWING ALL 106 SONGS" (83 on the disc plus the 23), sorted in with the disc's songs
  ("10's", "100,000 Years (Live)", "1901", "1969", "1983", then "20th Century Boy").
- **Highlight**: the album art showed (`gen/<short>_keep.png_ps3` opened), with album, genre, year,
  length, "Custom Songs" and the instrument icons, pro drums included. The preview opened the MOGG
  (built ahead by the background encoders on an earlier boot) and nothing crashed.
- **Play**: Pantera "10's" on guitar, Expert. The game opened `<short>.mid.edat` ("Assuming npdrm
  file is unencrypted"), `gen/<short>.milo_ps3` and the MOGG; notes scrolled, lyrics showed in time,
  and the song clock ran past 1:02 of 4:53, when the run was stopped. Windows' meter for rpcs3.exe
  over 15 s: every sample above -40 dBFS, peak -6.3 dBFS. Nothing was played on the keys, so
  whether each stem follows hits and misses was not checked, and nobody listened.
- **Not found, as with the customs**: `songs_upgrades`, `licenses`, `gen/songs.dtb`, `<short>.vfv`.
- No fatal error and no SPU stop in the log. All 16 MOGGs built so far pass `mogg_preflight.py`
  against 25 customs.

Two earlier boots that day did not reach the title. The first quit at the "Experimental Build
Warning" box, which got "No" from outside the test script (`run.ps1` now logs its own click); Qt
then crashed while quitting. The second sat on a black screen for over five minutes while the disk
was saturated and three encoders shared the CPU, and was stopped; the cause is not proven.

## Clone Hero charts (`notes.chart`)

A song folder with `notes.chart` and no `notes.mid` is converted to Rock Band MIDI when the layer scans
(`chart_to_midi` in `song_layer_formats.h`), and converted again once the stems are known, for the
drum layout and the audio length. What Rock Band cannot show is mapped or dropped, and the log says
so per song.

- **Guitar, bass and keys** (`*Single`, `*DoubleBass`, `*Keyboard`), all under the same rules,
  except that keys get no HOPO markers (Rock Band keys have none):
  - HOPOs follow Clone Hero's rule as Moonscraper and YARG state it: one note at most the
    threshold after the previous one, and not the same colours, so a note after a chord counts even
    when it is in the chord (YARG's `ChordHopoCancellation` is off for a `.chart` and on for a `.mid`:
    see "Preparing a `notes.mid`", step 5). The forced flag flips it; a tap becomes a HOPO. The threshold is
    song.ini's, as YARG works it out (MIT, read for behaviour: `hopo_frequency`; else half a beat or
    a third for `eighthnote_hopo` true or false; else `hopofreq`'s 1/24 to 1/4 of a whole note; else
    a third of a beat; a `.chart` adds resolution/192 to all but `hopo_frequency`), which is 65/192 of
    a beat by default. Tested against 17 values worked from YARG's expressions; every chart here is
    at 192 or 480 per beat, where the default equals the converter's earlier rule, and all 36
    outputs are unchanged. Every note gets a force marker, so the game's own HOPO rule never
    decides.
  - Open notes become green, and the single notes that climb away from them move up a lane so the
    passage keeps its shape; chords and orange notes stay. Open notes under a chord are dropped.
  - Sustains are trimmed the way Onyx does it for Rock Band, which cannot hold one fret while
    another is played: a chord holds as long as its longest note, ends 1/8 beat before the next one,
    and is no sustain at all below 3/8 beat.
- **Drums**:
  - Unflagged yellow, blue and green are toms, so a chart that is not pro has all toms, as Onyx
    writes for Rock Band.
  - 5-lane charts follow Onyx's map: yellow cymbal, blue tom, green tom; orange becomes the green
    cymbal, or the blue one beside a green tom. A chart is 5-lane when song.ini's `five_lane_drums`
    says so or, without it, when a lane-5 note comes before any cymbal flag in its drum sections in
    file order, as YARG decides. Otherwise a lane-5 note is a green tom, and once a cymbal flag makes
    the chart pro, one beside a green becomes a blue tom, or is dropped beside a blue too (YARG's
    `ResolveProDrumsGreenNotes`). The 18 library charts convert byte for byte as before.
  - Fills, rolls, overdrive and 2x kick are kept.
  - The mix event names the layout chosen from the stems.
- **Missing difficulties** (13 of the 16 guitar charts here have Expert only) are reduced from the
  nearest harder one, or copied from an easier one when there is none. The rules are fitted, not
  Harmonix's: each candidate was scored on how well it turns the official Expert of the official
  Rock Band charts in the library (512 guitar/bass and 256 drum tracks with all four difficulties)
  into the official lower difficulty, and the best kept.

  | | Guitar, bass, keys | Drums |
  |---|---|---|
  | Hard | notes at least 1/3 beat apart, chords of two | one instant per half beat, kicks 1/2 beat apart |
  | Medium | the strongest metric place in each beat, four lanes, chords of two, no HOPOs | one per beat, kicks a beat apart |
  | Easy | the strongest place in each two beats, three lanes, single notes, no HOPOs | one per beat, kicks two beats apart |

  Drums keep at most two gems at once, pads before a kick. Measured (medians per track): five-fret
  precision/recall 0.90/0.99 on Hard, 0.84/0.82 on Medium, 0.80/0.67 on Easy, 0.95-1.05x the
  official note count; the same frets at 93% of shared Hard ticks but only 64% on Medium and Easy
  (no simple fold did better: Harmonix chooses lanes by hand). Drums F1 0.90, 0.79 and 0.70. A C++
  test reproduces the fit's numbers from the converter's own functions.
- **Events**:
  - `[music_start]` goes at the first note's measure, `[music_end]` at the measure after the last
    note, and `[end]` at the last beat of the audio.
  - Sections are written as `[section Name]`, the RB1/RB2 form. Onyx maps 2,545 names Rock Band
    knows to `prc_` symbols, and so shows localized names; not embedded here.
  - A chart without sections gets the ten 10% ones Rock Band has names for (`prc_ugc_section_10_N`).
  - `BEAT` is generated, and `VENUE` gets the three events every custom opens with.
- **Vocals, from the lyrics**: a `.chart`'s lyrics carry no pitch, so they become a `PART VOCALS`
  of Rock Band's unpitched ("talky") syllables, scored on voice rather than pitch. Each lyric is
  marked `#` after any `-` / `=` join, as official vocals write it (1,090 `ma-#`, no `ma#-`), and
  sits on a note (pitch 60) running to the next syllable or the phrase's end, less a 32nd, at most
  a beat; a `+` slide lengthens the syllable before it. Phrases (note 105) run from each
  `phrase_start` to the next start or a `phrase_end`; a chart without any `phrase_start` gets
  phrases from gaps over two beats. Rich-text tags and display-only marks go. Tested on the 6
  library charts with lyrics: all 3,388 syllables land, the chart's text in order, inside their
  phrases; every other track is byte-identical to the conversion without vocals. **Unverified**
  in the game, including how an all-talky part scores; there is no overdrive in it.
- **Not converted**: rhythm, co-op lead and six-fret tracks (Rock Band has no part for them, and
  the log says so), the chart's `Offset` (YARG ignores it too;
  song.ini's `delay` is applied, see above). No chart in this library has bass or keys: the test copies each chart's guitar
  sections as bass and keys and checks the tracks come out equal, minus the markers on keys.

**Compared with Onyx** (measured, 2026-12-17). The installed Onyx's own Rock Band 3 build of six of the
charts (ITZY - ICY, Motive, If You Do, Hotel Room Service, NF - Fear, Psycho), compared in seconds:

| Compared | Result |
|---|---|
| Lead-in timing | identical: +2 s on If You Do, +1 s on ICY, Hotel and Psycho |
| Expert gems | identical on every chart |
| HOPO decisions | identical (0 of 3,226 differ) |
| Sustains | identical |
| Drum tom/cymbal calls | 2 of 676 differ on Hotel |
| Automatic sections | the same names |
| Psycho's yellow drums | differ: Onyx imported that chart as 4-lane, this keeps Onyx's own 5-lane map |

**Licence: decide before this goes further.** Onyx is GPL-3 (its `LICENSE.txt`) and this fork's files
are GPL-2.0-only (README). The open-note pass (`shift_open_notes`) is a step-by-step translation of
Onyx's `noOpenNotesNewAlgorithm`, read from its source, and GPL-3 code cannot be combined into a
GPL-2.0-only program. The other Onyx-sourced items are rules and constants: the 2.6 s lead-in, the
sustain thresholds, the 5-lane map, the section-name characters and the HOPO rule. The plain fallback
is "an open note becomes green", which this converter had before. It is in `4a5b87cdc`, already on
the public branch.

## Open risks

1. **0x0A or 0x0B.** 0x0B **plays** (second run). 0x0A has not been tried in the game.
2. **No milo.** **Settled for the empty milo**: the game opened it and played the song (second run).
   `RPCS3_SONG_LAYER_MILO=none` has not been tried.
3. **Stat at scan time.** **Settled**: the game opened no MOGG while building the library.
4. **First-play wait.** **Seen**: the game opens the MOGG when a song is *highlighted* (the
   preview), on its main thread, so the encode freezes the menu (36.7 s for a 5:24 song). Encoding
   ahead in the background is now required, not optional.
5. **Plain MIDI as `.mid.edat`**: **settled**, the game read it as unencrypted and played it
   (second run).
6. **Converted and padded MIDIs**: written by the layer's own MIDI writer, never played. A
   `VENUE` of three events (charts, and the 65 Rock Band 4 MIDIs) is enough for the game: **unverified**.
7. **Mixed drum stems**: summed at full level they went over full scale (+2.4 and +5.5 dB over
   whole songs; the -0.06 dB first written here was measured on a 40-second excerpt). Now limited
   to -1 dBFS (see **Audio**). Whether the game's decoder would have clipped them is not known; the
   limited kits have not been heard.
8. **Album art**: **shown** by the game for a song folder's `album.jpg` (second run). Package art
   has not been seen in the game.
9. **Large libraries.** The scan runs at every boot, before the game starts, and keeps no cache
   between boots. Its note work measures 2.37 ms per `notes.mid` (283 library MIDIs, read,
   summarized and prepared: 670 ms) and 4.29 ms per `notes.chart` (18 charts: 77 ms) on this PC with
   the files cached (`tools/cpp/time_prepare.cpp`), so about 12 s per 5,000 songs before reading
   the files from disk and the stems' lengths, which are not measured. The mount line in the log
   now gives the whole scan's time: 23 song folders took 39 s on their first boot (disk saturated
   by an unrelated job) and 77-532 ms afterwards. Whether the game has a song-count limit is not
   known here.

The proof asked for (a layer song playing, with a log excerpt showing the MOGG and the MIDI opened)
was met on 2026-12-17 for one song folder (see "Second run in the game"). Packages (`rb3con`),
`.sng` files, `.chart` songs and a library of hundreds of songs have not been played yet.

## Installing packages offline (2026-12-17)

The layer needs the fork's build; the build in the live install does not have it. For songs that
need no audio conversion there is a second route that works with any RPCS3 build: write a real pack
into `dev_hdd0` ahead of time. The tools are outside this repo, in the song-layer work folder
(`tools/pkg_install/`); they are recorded here so the route is not lost.

- **`pkg_install.cs`** (C#, `dotnet run`): installs a PS3 `.pkg` the way `Crypto/unpkg.cpp` does,
  without starting RPCS3: the header and the title id at offset 55 (metadata packet 0xA wins), the
  debug keystream (SHA-1 of `d0,d0,d1,d1,0,0,0,block`) or retail AES-CTR (with the IDU-key retry),
  folders for types 4 and 0x12, and an existing file kept unless the entry has the overwrite bit.
  Stricter than RPCS3: a top-level file of a title folder that already exists (`PARAM.SFO`,
  `ICON0.PNG`, `PS3LOGO.DAT`) is never replaced, so a DLC pack cannot overwrite RB3's own
  `PARAM.SFO`; SDAT entries and names RPCS3 would escape are refused; files are written as
  `.pkgpart` and renamed; the run waits while `rpcs3` is running, on all cores but two (`--background` for idle CPU and IO
  priority, which ran at 6-9 MB/s while a game was being played).
  Its SHA-1 for the debug keystream is specialised for the one input shape and checked against
  `SHA1.HashData` at nine counters before use (a mutated copy fails that check).
- **`pack_check.py`**: each `songs.dta` song path (a `"string"` or a `'symbol'`) has a MOGG of version
  0x0A-0x10 and a chart starting `NPD\0` or `MThd`. Negative controls: a folder with no dta exits 2;
  a dta naming a missing song exits 4.
- **`con_install.py`**: Xbox CON/LIVE songs into a `Customs` pack under `BLUS30463/USRDIR`, with the
  layer's rules (`scan_package`, `package_mogg_for_ps3`): MIDI as plain `.mid.edat`, 0x0A MOGGs
  encrypted as 0x0B with the layer's IV recipe, `milo_xbox` as `milo_ps3`, `png_xbox` word-swapped to
  `png_ps3`, and the three `songs.dta` fixes. A song folder name another pack already uses is
  skipped. A PS3 song folder is copied as its own pack. **checked**: on six Onyx-built CONs, every
  0x0B MOGG decrypts to the source's Ogg bytes (first 200 KB compared), and `pack_check` passes.
- **`add-songs.ps1`**, run by `RBSONGS\Add songs.cmd`: unpacks `.zip`/`.7z`/`.rar` (three levels),
  installs `.pkg` files (each `.pkg` deleted only after install and `pack_check` both pass, on
  the owner's instruction), installs CONs and PS3 folders (sources moved to `installed\sources`), and
  lists Clone Hero / YARG songs as not installed (they need the encode).

**First use** (2026-12-17): 19 community PKGs, 56 GB, about 2,100 songs plus the RB3 pro-upgrade
pack; 16 install to `BLUS30050`, 3 to `BLUS30463`. **checked**: every installed pack passes
`pack_check` before its `.pkg` is deleted. **unverified**: the game listing and playing them.

**Found on the way, a layer defect**: `formats::dta_song_folder` only finds `"songs/`; an
Onyx-written `songs.dta` (seen in these PKGs) writes the path as a symbol, `('name'
'songs/x/x')`, so the layer would skip such a CON entry. Fixed the same day: it accepts either quote
(no local compiler here, so CI builds it; not run in the game).

## Pack size is menu stutter (2026-12-17)

- **measured** (a 3.6 h play log, 18 installed packs of 121-310 KB): highlighting a DLC song in the
  song list opens `<pack>/songs/<song>/<song>/../../songs.dta` four times on the PPU main thread;
  the fourth open reads the whole file and holds it for the parse. 107 highlights, 107 whole-file
  reads, no cache: a song highlighted again is parsed again. The hold fits **1.8 ms + 0.47 ms per
  KB** across the 18 pack medians (largest residual 9.6 ms), so a 160-song pack (310 KB) costs
  about 145 ms a highlight and a 10-song pack (about 19 KB) is predicted at about 10 ms. That
  prediction is **unverified**: it extrapolates below the smallest measured file.
- **measured** (same log): the pro-upgrade list `songs_upgrades/upgrades.dta` is read once at boot,
  not per highlight, so the upgrade pack's size does not matter here.
- **Consequence for the layer**: v0 served every layer song from one pack, `SONGLAYER`, with one
  merged `songs.dta`. A 1,000-song folder would make that file about 2 MB, so about a second per
  highlight by the fit above. Changed (5ff82fece): the layer writes packs of
  `RPCS3_SONG_LAYER_PACK_SONGS` songs (default 10) in title order, `SONGLAYER001`, `002`, ...; each is a
  cache folder holding only its `songs.dta`, mounted at `USRDIR/<pack>`, with every song's cache folder
  mounted at `USRDIR/<pack>/songs/<folder>`. The song cache is unchanged, so a song moving between packs
  rebuilds nothing. Read off `VFS.cpp`: `vfs::get` resolves `..` lexically (so a highlight's
  `<song>/<song>/../../songs.dta` reaches its pack's list) and lists mounts below a mount (the fork's
  own change for `SONGLAYER`). Mount names match case exactly, where the Windows host folders did not,
  so each song folder is also mounted under its entry key's and its lower-case spelling when those
  differ only in case. **unverified**: the game with these packs; that the game never spells a song
  folder in another case (the play log could not test it: every installed folder is lower case).
- **Tools**: `split_packs.py` splits installed packs into packs of N songs (default 10; folder renames
  plus short `songs.dta` files, entries byte for byte, so song ids do not change), refuses while
  RPCS3 runs, and undoes from a manifest. `con_install.py` now fills `Customs`, `Customs-02`, ... with
  at most 10 songs each and splits a large PS3 folder after copying it. **checked** in scratch on
  copies of two real lists (163 and 130 songs): split, `pack_check`, entries identical, undo
  byte-identical, three refusals. **unverified**: the game with split packs; the boot scan's added
  per-pack cost (the fit's intercept suggests about 2 ms a pack, under half a second for ~215 packs).

## v1 plan

- **No external ffmpeg.** Vendor libogg + libvorbis as submodules for multichannel encoding, and
  decode stems through RPCS3's bundled avcodec (it has vorbis, opus and mp3 decoders: measured).
- **Encode ahead.** Done in `feat/song-folder-layer` after the first run (see "What v0 does"): in
  the background while the game runs, and for a whole library at once with `--song-layer-build`.
  A MOGG built ahead was played in the second run; a whole library built ahead has not been booted.
- **Empty lipsync milo**: done (see "Lipsync"), written from the measured layout, not from Onyx
  (GPL-3). **unverified** in the game.
- **Album art**: done for song folders and packages (see "Album art"). **unverified** in the game.
- **Downloaded customs (`rb3con`, Xbox CON)**: done for 0x0A/0x0B MOGGs (see "What v0 does").
  Still open: 0x0C/0x0D MOGGs (10 of the 35 here).
- **Clone Hero charts**: `.chart` → MIDI is done, guitar, bass, keys and drums (see "Clone Hero
  charts", including reduced difficulties). `BEAT` / `EVENTS` are made for a `notes.mid` without
  them; lyrics become unpitched vocals.
- A settings entry in the GUI's VFS tab.
- **Skipping the encode altogether**: scoped in `RB3DX-AUDIO-HOOK.md` (2026-12-17). The game falls
  back to `<name>.wav` (16-bit PCM) when `<name>.mogg` is missing. Its WAV reader is mono or stereo
  only, but the stream behind it takes N channels. Not yet run in the game.

## Prior art

- **YARG.Core** (MIT): read for behaviour only, at `master` 143cf57c6f (2026-12-16), for song.ini's
  `delay`, preview, HOPO and `multiplier_note` keys, the `.chart` `[Song]` keys it reads, and its
  `.sng` reader. No code is taken from it. (Commit 1ba1c5dc3's message calls that branch `main`; it
  is `master`.)

`ogg-as-mogg-shim` (3 commits, not merged) presents a plain `.ogg` as an unencrypted MOGG by
wrapping the file in `sys_fs` and synthesizing the header on the fly. The layer started from its
seek-table algorithm (one entry per 20000 samples on 0x8000-byte steps) and has since changed the
sample of each step to the customs' rule (above). It writes a real cached file instead of a live
wrapper, mixes stems, encrypts as 0x0B by default, and builds the DTA and the pack.
