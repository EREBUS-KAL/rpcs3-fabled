#pragma once

#include <string>

// Song layer: presents a host folder of YARG / Clone Hero songs (song.ini + notes.mid + audio
// stems) to Rock Band 3 as one more DLC pack under /dev_hdd0/game/<title>/USRDIR/SONGLAYER,
// without anything being written to dev_hdd0. The pack lives in RPCS3's cache folder; the song
// list and MIDI files are refreshed at every boot, and each song's MOGG is encoded the first
// time the game opens or stats it, then kept until a stem changes. See RB3DX-SONG-LAYER.md.
namespace song_layer
{
	// Builds the pack and mounts it if this title is Rock Band 3 and a source folder is set
	// (VFS "Song layer folder", or the RPCS3_SONG_LAYER_DIR environment variable). Call once
	// per boot, after /dev_hdd0 is mounted and before the game runs.
	void on_boot(const std::string& title_id);

	// Called with the host path of a file the guest is about to open or stat. If the path is a
	// song-layer MOGG that has not been encoded yet (or a stem changed since), encodes it now.
	// Cheap no-op for every other path.
	void prepare(const std::string& local_path);
}
