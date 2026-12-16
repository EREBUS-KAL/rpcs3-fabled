# Rock Band 3 Deluxe song layer

Goal: point RPCS3 at a folder of YARG / Clone Hero songs (`song.ini` + `notes.mid` + audio stems)
and have Rock Band 3 Deluxe list and play them as if they were an installed PS3 DLC pack. The user
does not convert anything and nothing is copied into `dev_hdd0`.

Status: **prototype, not yet proven in the game.** `song_layer.cpp`, `sys_fs.cpp` and the
`VFS.cpp` change pass a local MSVC syntax check; the full build is CI's. It has not been run
against the game yet. The questions only a game run can settle are listed under
[Open risks](#open-risks-the-proof-run-settles).

Evidence labels used below: **measured** (run or read on this machine, with the source named),
**code** (read in this tree, with the line), **relayed** (read by a research agent in another
project's source, not re-checked here), **unverified** (believed, not checked).

## How Rock Band 3 finds DLC on RPCS3

- **measured** (RPCS3 log of RB3DX booting, 2026-12-16): the game opens
  `/dev_hdd0/game/BLUS30463/USRDIR`, stats every entry in it (`USRDIR/gen`, and any other folder
  present), and later opens `<folder>/songs`, `<folder>/songs_upgrades` and `<folder>/licenses` for
  each one. So any folder inside `USRDIR` that holds `songs/songs.dta` is a DLC pack.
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
- It encodes a song's stems into a MOGG the first time the game stats or opens that song's audio
  (`sys_fs.cpp:1176` in `lv2_file::open_raw`, `sys_fs.cpp:2026` in `sys_fs_stat`). After that the
  MOGG is reused, and it is rebuilt only if a stem changes.
- **code**: a mount nested below another mount did not show up in a directory listing
  (`vfs::get` listed the children of the mount that resolved the path, not of the directory asked
  for; `VFS.cpp`, the old "Extract mounted subdirectories (TODO)"). Fixed at `VFS.cpp:257`; without
  it `SONGLAYER` would never appear when the game lists `USRDIR`. `sys_fs_opendir` already appends
  those names as directories (`sys_fs.cpp:1868`).

For: the song folder stays the source of truth; adding a song is dropping a folder in it; nothing
is written into the game install; only songs actually played are encoded. Against: it lives in the
fork, so it has to be carried across upstream merges (five small hunks outside the new file), and
the first play of each song waits for its encode.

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
| Disk | MOGG cache for played songs only | n/a | full MOGG copy of the library |
| Works on stock RPCS3 | no (fork) | yes | yes |
| First play of a song | waits for the encode (see risks) | n/a | instant |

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

- **Formats**: folders with `song.ini` + `notes.mid` + `.ogg` / `.opus` / `.mp3` / `.wav` stems
  (YARG.Core stem names: `song`, `guitar`, `bass`, `rhythm`, `keys`, `vocals`, `vocals_1/2`,
  `drums`, `drums_1..4`, `crowd`). Scanned recursively, up to 8 levels deep, stopping at the first
  `song.ini`.
- **Coverage of this library (measured** with a scan of `E:\GAMES\YARC\Songs`): 301 song folders;
  283 have a `notes.mid` with `BEAT` and `EVENTS` tracks and load; 18 are `.chart`-only and are
  skipped. Stems found: 1,846 `.ogg`, 13 `.mp3`.
- **Audio**: one MOGG per song, built by an external ffmpeg with libvorbis. Every stem becomes
  stereo, in Onyx's channel order (drums, bass, guitar, vocals, keys, backing, crowd); a charted part
  with no stem gets one silent channel, because the game freezes when a part owns no channel
  (**relayed**, Onyx). Totals of 3 to 8 channels are padded to 9, because ffmpeg's libvorbis
  wrapper reorders those counts into speaker order and would scramble the instruments
  (**unverified**, recalled, not measured).
  RPCS3's bundled ffmpeg cannot do this: its native Vorbis encoder "only supports 2 channels"
  (**measured**), and it has no libvorbis (**measured**: encoders in the shipped `avcodec-61.dll` are
  vorbis, opus, aac, flac, mpeg4, pcm, h264_mf).
- **songs.dta**: fields follow Onyx's RB3 import: `version 30`, `format 10`, `hopo_threshold
  170`, `rating 2` (Unrated is locked on PS3, per Onyx), `game_origin ugc_plus`, `song_id` from a hash
  of the folder path. Difficulty ranks come from the `diff_*` keys in `song.ini`; the rank tables are
  **unverified** approximations.
- **Configuration** (`config.yml`, section `VFS`, or environment variables, which take precedence):

  | Setting | Variable | Meaning |
  |---|---|---|
  | `Song layer folder` | `RPCS3_SONG_LAYER_DIR` | the song folder; empty turns the layer off |
  | `Song layer ffmpeg` | `RPCS3_SONG_LAYER_FFMPEG` | an ffmpeg with libvorbis (default `ffmpeg` on `PATH`) |
  | (none) | `RPCS3_SONG_LAYER_MOGG` | `0b` (default), `0a`, or `both`: list every song twice, the copy with an unencrypted MOGG titled `… [0A]` |

  Only Rock Band 3 (`BLUS30463`, `BLES00986`) is affected. The pack and the MOGG cache live in
  `<cache>/songlayer/<title>/SONGLAYER/`. The log channel is `SongLayer`.

## Open risks the proof run settles

1. **0x0A or 0x0B.** The fork's `ogg-as-mogg-shim` branch says RB3DX loads 0x0A directly (the
   commit cites no test); Onyx says PS3 RB3 cannot. Default is 0x0B. `RPCS3_SONG_LAYER_MOGG=both`
   answers it in one session.
2. **No milo.** Onyx always writes an empty lipsync `.milo_ps3`; v0 writes none. Missing, it may
   only lose lip sync, or it may fail the song. Unknown.
3. **Stat at scan time.** If the game stats every song's MOGG while building the library, every
   song is encoded at boot, which with the full library takes a long time. The log shows it: `Encoding`
   lines before the menu. The fix is a placeholder file at boot, with the encode moved to open.
4. **First-play wait.** The calling game thread waits in `open` for the encode (about a tenth of
   the song's length, one measurement). **code**: it is put to sleep first (`lv2_obj::sleep` in
   `sys_fs_open` / `sys_fs_stat`) and no mount lock is held, so other threads keep running. Whether
   the game tolerates the wait is unverified.
5. **Plain MIDI as `.mid.edat`**: supported by the RPCS3 code cited above; not yet seen in the game.

The proof is: the song in the RB3DX music library (screenshot), and a log excerpt with
`SongLayer: Mounted`, the `Built '<...>.mogg'` line and the song playing.

## v1 plan

- **No external ffmpeg.** Vendor libogg + libvorbis as submodules for multichannel encoding, and
  decode stems through RPCS3's bundled avcodec (it has vorbis, opus and mp3 decoders: measured).
- **Encode ahead.** A background thread after boot, so a first play rarely waits.
- **Empty lipsync milo**, written by our own serializer from the container format (Onyx's is GPL-3).
- **Album art**: `album.png`/`.jpg` → `png_ps3` (DXT1 with mipmaps).
- **Downloaded customs (`rb3con`, Xbox CON)**: read the STFS container, take `songs.dta`, MOGG,
  MIDI and milo as they are, and byte-swap `png_xbox` into `png_ps3`. This covers the "DLC
  downloaded online" case: 24 such files are in the library today.
- **Clone Hero charts**: `.chart` → MIDI, and generate `BEAT`/`EVENTS`/`[end]` for MIDIs without
  them (the 18 skipped songs, and CH-only charts in general).
- A settings entry in the GUI's VFS tab.

## Prior art

`ogg-as-mogg-shim` (3 commits, not merged) presents a plain `.ogg` as an unencrypted MOGG by
wrapping the file in `sys_fs` and synthesizing the header on the fly. The layer keeps its seek-table
algorithm (one entry per 20000 samples on 0x8000-byte steps) but writes a real cached file instead
of a live wrapper, mixes stems, encrypts as 0x0B by default, and builds the DTA and the pack.
